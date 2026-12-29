#include "engine/StopProcessor.h"

namespace ta2 {
namespace engine {

StopProcessor::Outcome StopProcessor::process(const RawStop& raw) {
  Outcome out;
  if (!s_.isAttached() || !s_.stepper().stopped()) return out; // 古い通知（detach 済み等）

  if (raw.threadStart && s_.stepper().stopIsThreadStart()) {
    // 新スレッド生成の内部停止（_pthread_start フック命中）。画面には出さず、HW ブレイクを全スレッド
    // （生成直後の新スレッドを含む）へ貼り直してから即 cont する。デバッグレジスタはスレッド単位なので、
    // これで設定後に生まれたスレッドでも HW ブレイク/ウォッチが効く。見える停止は 0 回。
    // 対象がまだ suspend 中のうちに貼り直す（走り出した後だと新スレッドが番地を通過して取りこぼす）。
    s_.syncHwBreaks();
    out.kind = Outcome::Internal;
    out.threadStart = true; // イメージ変化は無い。Debugger は ImagesChanged を出さず cont するだけ
    return out;
  }

  if (raw.imageLoad && s_.stepper().stopIsImageLoad()) {
    // dlopen 等でイメージが増減した内部停止。画面には出さず（止まって見せず）、イメージ一覧を
    // 更新して、新しく載ったイメージの保留ブレイクを装着してから即 cont する。芋づる式の
    // ロードでも見える停止は 0 回。ロード直後＝そのコードを実行する前に張るので初回呼び出しも捕まえる。
    out.kind = Outcome::Internal;
    out.imagesChanged = s_.refreshImages();
    out.pendingApplied = bps_.applyPending();
    out.breakpointsChanged = out.pendingApplied > 0;
    // ここでは cont しない。呼び出し側（Debugger::handleRawStop）が、名前予約ブレイクの解決（評価器を
    // 持つのは上位）まで終えて対象がまだ suspend 中のうちに装着してから cont する。ここで cont すると
    // 走り出した対象へ後追いで INT3 を書くことになり、dlopen 直後のコードを取りこぼす。
    return out;
  }

  out.imagesChanged = s_.refreshImages();
  s_.refreshAnnotations();            // ユーザ注釈を（外部編集を含め）読み直し、停止表示・BT に反映
  s_.syscalls().refineStopThread();   // syscall 停止キャッチポイントなら発火スレッドを確定（複数スレッド対応）
  s_.warmSymbols();                   // 初回停止でイメージが揃ったら裏でシンボルを先読み（冪等）
  if (opts_.dyldNotifier || opts_.autocmd) s_.dyld().ensure(); // dlopen 追従フックを設置（冪等）。autocmd 有効ならバッチでもロード時適用のため張る

  AutoRunner::Verdict av = auto_.onStop(s_);
  if (av.keepGoing) {
    s_.stepper().stepInto(); // まだ興味なし → さらに 1 命令
    out.kind = Outcome::AutoContinued;
    return out;
  }

  out.kind = Outcome::Stopped;
  out.info = buildStopInfo(av);

  // 一度きり（tb/tbh）ブレイク命中なら、この停止を見せた上でその場で削除する（次の継続では止まらない）。
  // 例外停止は除く（クラッシュは別物）。v1 onStoppedEvent と同じ扱い。
  if (out.info.exception == 0) {
    const Breakpoint* ub = s_.breaks().userAt(out.info.pc);
    if (ub && ub->oneshot && ub->enabled) {
      int id = ub->id; bool hw = ub->hw;
      if (s_.breaks().removeId(id)) {
        if (hw) s_.syncHwBreaks();
        out.info.notes.push_back(Msg::of(MsgId::BpOneshotDeleted).num("id", id));
        out.breakpointsChanged = true;
      }
    }
  }

  // (A) 保険: 確定停止のたびに HW ブレイクを全スレッドへ貼り直す（_pthread_start を通らない GCD/
  // ワークキュー等のスレッドも、次に停止したこの時点で武装される）。HW が無ければ何もしない。
  // 停止中なので syncHwBreaks は suspend せず全スレッドへ書くだけ＝安い。
  if (s_.breaks().hasAnyHw()) s_.syncHwBreaks();

  // 起動直後の確定停止（エントリ）で、保存ブレイクを一度だけ復元する（images が揃ったこの時点で）。
  if (restorePending_) {
    restorePending_ = false;
    int n = bps_.restoreSaved();
    if (n > 0) { out.info.notes.push_back(Msg::of(MsgId::BpRestored).num("n", n)); out.breakpointsChanged = true; }
    if (bps_.pendingCount() > 0)
      out.info.notes.push_back(Msg::of(MsgId::BpRestorePending).num("n", (int64_t)bps_.pendingCount()));
  }
  // dlopen 等で後からロードされたイメージの保留ブレイクを、イメージが揃ったこの停止で張り直す。
  int pend = bps_.applyPending();
  if (pend > 0) {
    out.info.notes.push_back(Msg::of(MsgId::BpRestoredNewLoad).num("n", pend));
    out.pendingApplied = pend;
    out.breakpointsChanged = true;
  }
  return out;
}

StopInfo StopProcessor::buildStopInfo(const AutoRunner::Verdict& av) {
  // refineStopThread で停止スレッド / PC が確定した後の値を使う（積まれた RawStop は暫定のことがある）。
  RawStop cur = s_.stepper().rawStop();
  StopInfo info;
  info.pc = cur.pc;
  info.thread = (ThreadId)cur.thread;
  info.where = s_.describe(cur.pc);
  SourceLoc loc;
  if (s_.sourceLineFor(cur.pc, loc)) info.source = loc;

  const Breakpoint* ub = s_.breaks().userAt(cur.pc);
  bool bpHit = ub && ub->enabled;
  if (bpHit) { info.bpId = ub->id; info.bpHits = ub->hits; info.bpHw = ub->hw; }
  if (cur.watchId >= 0) {
    if (const Breakpoint* wb = s_.breaks().byId(cur.watchId)) {
      info.watchId = cur.watchId; info.watchAddr = wb->addr; info.watchHits = wb->hits;
    }
  }
  info.exception = (int)cur.exception;
  info.code0 = cur.code0;
  info.faultAddr = (uint64_t)cur.code1;
  if (cur.syscallCatch) info.syscallCaught = cur.syscallName;
  info.reason = stopReasonMsg(cur);
  SyscallCall sc;
  if (s_.syscallAtStop(sc)) info.syscall = sc;
  info.callAnnotation = s_.callAnnotationAtStop(); // PC が call で既知関数/objc_msgSend なら引数注釈
  info.autoStop = av.why;
  info.autoSteps = av.steps;

  if (cur.exception != 0)             info.kind = StopKind::Exception;
  else if (cur.syscallCatch)          info.kind = StopKind::SyscallCatch;
  else if (info.watchId >= 0)         info.kind = StopKind::Watchpoint;
  else if (bpHit)                     info.kind = StopKind::Breakpoint;
  else if (av.wasAuto)                info.kind = StopKind::Auto;
  else if (entryPending_)             info.kind = StopKind::Entry;
  else if (cur.manual)                info.kind = StopKind::Interrupt;
  else if (lastResume_ == Resume::StepInto || lastResume_ == Resume::StepOver ||
           lastResume_ == Resume::StepOverHw) info.kind = StopKind::Step;
  else                                info.kind = StopKind::Unknown;
  entryPending_ = false;
  return info;
}

} // namespace engine
} // namespace ta2
