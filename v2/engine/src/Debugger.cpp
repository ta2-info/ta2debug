#include "engine/Debugger.h"

#include <fstream>
#include <type_traits>
#include <utility>

#include "core/Annotations.h"

namespace ta2 {
namespace engine {

Debugger::Debugger(EngineOptions opts)
  : opts_(opts),
    session_(inbox_),
    bps_(session_),
    stops_(session_, bps_, auto_, opts_),
    jobs_(session_, inbox_) {
  session_.warmer().setEnabled(opts_.warmSymbols); // バッチは先読みしない
  autocmd_.store(opts_.autocmd); // dylib ロード時の .ta2cmd 自動適用（--no-autocmd で false）
  if (opts_.threaded) engine_ = std::thread([this] { engineLoop(); });
}

Debugger::~Debugger() {
  // 1) ジョブへ中止要求（探索を早く打ち切らせる。フラグを立てるだけ）
  jobs_.cancel();
  // 2) エンジンスレッドを止める（処理中の 1 件が終わってから抜ける。ロックは持たずに join）
  if (engine_.joinable()) {
    InboxItem q;
    q.kind = InboxItem::Quit;
    inbox_.push(std::move(q));
    engine_.join();
  }
  // ジョブのワーカを join（エンジンスレッド停止後なので finish() と競合しない。結果は捨てる）
  jobs_.shutdown();
  quit_ = true;
  // 3) 対象を手放す。順序は TargetSession::detach（dtrace 停止 → 先読み停止 → 終了監視停止 →
  //    例外スレッドへ Detach を渡して ack 待ち → 例外ポート復元 → Target::detach）。
  {
    std::lock_guard<std::mutex> lk(stateMu_);
    detachSession();
    state_ = RunState::Idle;
  }
  // 配り残しのイベントは捨てる（購読側はもう居ない前提）。
}

// ---- 購読 ----

SubscriptionId Debugger::subscribe(IEventSink* sink) {
  std::lock_guard<std::mutex> lk(subMu_);
  SubscriptionId id = nextSub_++;
  sinks_.emplace_back(id, sink);
  return id;
}

void Debugger::unsubscribe(SubscriptionId id) {
  std::lock_guard<std::mutex> lk(subMu_);
  for (auto it = sinks_.begin(); it != sinks_.end(); ++it)
    if (it->first == id) { sinks_.erase(it); break; }
}

void Debugger::emit(DebugEvent ev) {
  std::lock_guard<std::mutex> lk(outMu_);
  outbox_.push_back(std::move(ev));
}

void Debugger::flushEvents() {
  std::vector<DebugEvent> evs;
  { std::lock_guard<std::mutex> lk(outMu_); evs.swap(outbox_); }
  if (evs.empty()) return;
  std::vector<std::pair<SubscriptionId, IEventSink*>> sinks;
  { std::lock_guard<std::mutex> lk(subMu_); sinks = sinks_; }
  for (const auto& ev : evs)
    for (const auto& s : sinks)
      if (s.second) s.second->onEvent(ev);
}

// ---- 投入 ----

RequestId Debugger::post(Command cmd) {
  RequestId id = nextRequest_.fetch_add(1);
  InboxItem it;
  it.kind = InboxItem::Command;
  it.request = id;
  it.command = std::move(cmd);
  inbox_.push(std::move(it));
  return id;
}

void Debugger::cancel(RequestId id) { jobs_.cancel(id); }

void Debugger::interrupt() {
  InboxItem it;
  it.kind = InboxItem::Interrupt;
  inbox_.push(std::move(it));
}

// ---- 受信箱の処理 ----

void Debugger::engineLoop() {
  InboxItem it;
  while (!quit_.load()) {
    if (!inbox_.pop(it, -1)) continue;
    processItem(it);
  }
}

size_t Debugger::pump() {
  if (opts_.threaded) return 0;
  size_t n = 0;
  InboxItem it;
  while (!quit_.load() && inbox_.pop(it, 0)) { processItem(it); n++; }
  return n;
}

bool Debugger::pumpWait(int timeoutMs) {
  if (opts_.threaded) return false;
  InboxItem it;
  if (quit_.load() || !inbox_.pop(it, timeoutMs)) return false;
  processItem(it);
  pump();
  return true;
}

void Debugger::processItem(InboxItem& item) {
  {
    std::lock_guard<std::mutex> lk(stateMu_);
    handleItem(item);
  }
  flushEvents(); // ロックを放してから配る
}

void Debugger::handleItem(InboxItem& item) {
  switch (item.kind) {
    case InboxItem::Command:
      handleCommand(item.request, item.command);
      break;
    case InboxItem::RawStop:
    case InboxItem::TargetExited:
      if (item.generation != inbox_.generation()) break; // 手放した対象の通知は捨てる
      if (jobs_.running()) {
        // 探索ワーカはイメージ一覧・シンボル表を読んでいる。停止の後処理（イメージ更新など）は
        // それらを書き換えるので、ジョブの完了（または中止）まで保留する。
        deferred_.push_back(std::move(item));
        break;
      }
      if (item.kind == InboxItem::RawStop) handleRawStop(item.stop);
      else handleTargetExited();
      break;
    case InboxItem::WarmProgress:
      if (item.generation != inbox_.generation()) break;
      emit(ev::Progress{ev::Progress::Warm, item.done, item.total, item.active});
      break;
    case InboxItem::JobProgress:
      if (jobs_.running()) emit(ev::Progress{ev::Progress::Search, item.done, item.total, true});
      break;
    case InboxItem::JobDone:
      handleJobDone();
      break;
    case InboxItem::Interrupt:
      handleInterrupt();
      break;
    case InboxItem::Quit:
      quit_ = true;
      break;
  }
}

void Debugger::handleCommand(RequestId id, Command& c) {
  // 非同期ジョブ（シンボル探索）実行中は次のコマンドを受けない（対象状態を同時に触らない）。
  if (jobs_.running()) { finishErr(id, Msg::of(MsgId::ErrJobBusy)); return; }
  // 疑似関数呼び出しの進行中は他コマンドを受けない（透過実行中で対象を触れない）。
  if (pendingCall_.active) { finishErr(id, Msg::of(MsgId::ErrCallInProgress)); return; }
  // コマンド実行前のこの境界で、イメージ一覧とユーザ注釈を最新化する（v1 runCommand 冒頭）。
  refreshLocked();
  std::visit([this, id](auto& x) { exec(id, x); }, c);
}

void Debugger::handleRawStop(const RawStop& raw) {
  // 疑似関数呼び出し中なら、この停止は call の戻り（または中断）。消費して状態を復元し、通常処理はしない。
  if (pendingCall_.active) { if (resolvePendingCall()) return; }
  StopProcessor::Outcome o = stops_.process(raw);
  // 名前で予約したブレイク（未ロードのライブラリのシンボル／注釈名）も、イメージが増えたこの停止で張れたら張る。
  // StopProcessor は評価器を持たないのでここ（評価器を持つ Debugger）で行う。dlopen 内部停止でも張る
  // ＝そのコードを実行する前に装着されるので初回呼び出しも捕まえる。
  // 新スレッド生成の内部停止（threadStart）はイメージ変化が無いので名前予約の再評価も不要。
  bool resolveNames = (o.kind == StopProcessor::Outcome::Internal && !o.threadStart) ||
                      o.kind == StopProcessor::Outcome::Stopped;
  int napplied = resolveNames ? applyPendingNames() : 0;
  // dylib ロード時: 新規ロードのイメージの commands/<UUID>.ta2cmd を cont 前に適用（初回呼び出し前に武装）。
  // 内部停止(dlopen)・確定停止の双方で走査（UUID デデュープ）。evalSync 同期なので cont 前に張り切る。
  int nautocmd = resolveNames ? applyAutocmdCommands() : 0;
  switch (o.kind) {
    case StopProcessor::Outcome::Dropped:
      break;
    case StopProcessor::Outcome::Internal:
      // 内部停止の透過処理。Stopped は出さない（UI からは Running のまま）。
      //  - dlopen: 保留ブレイク（保存／名前予約）を対象が suspend 中のうちに装着し終えてから cont。
      //  - threadStart: StopProcessor が既に HW を全スレッドへ貼り直し済み。イメージ変化は無い。
      if (!o.threadStart) emit(ev::ImagesChanged{o.pendingApplied, true});
      if (o.breakpointsChanged || napplied > 0 || nautocmd > 0) emit(ev::BreakpointsChanged{});
      setState(RunState::Running);
      session_.stepper().cont();
      break;
    case StopProcessor::Outcome::AutoContinued:
      setState(RunState::Running); // auto の途中経過は公開しない
      break;
    case StopProcessor::Outcome::Stopped:
      stopInfo_ = o.info;
      if (o.imagesChanged || o.pendingApplied > 0) emit(ev::ImagesChanged{o.pendingApplied, false});
      if (o.breakpointsChanged || napplied > 0 || nautocmd > 0) emit(ev::BreakpointsChanged{});
      setState(RunState::Stopped);
      emit(ev::Stopped{o.info});
      break;
  }
}

void Debugger::handleTargetExited() {
  if (!session_.isAttached()) return;
  detachSession(); // 片付け（死んだ task への操作は無害に失敗する）
  setState(RunState::Idle);
  emit(ev::TargetExited{});
}

void Debugger::handleJobDone() {
  if (!jobs_.running()) return;
  JobRunner::Outcome o = jobs_.finish();
  emit(ev::Progress{ev::Progress::Search, 0, 0, false}); // 探索の進捗表示を消す
  if (o.cancelled) finishErr(o.request, Msg::of(MsgId::ErrJobCancelled)); // ユーザが打ち切った
  else if (o.apply) o.apply(o.ok, o.value, o.error);
  // ジョブ中に保留した停止・終了を、元の順序で受信箱の先頭へ戻す。
  for (auto it = deferred_.rbegin(); it != deferred_.rend(); ++it) inbox_.pushFront(std::move(*it));
  deferred_.clear();
}

void Debugger::handleInterrupt() {
  if (auto_.interrupt()) {
    emit(ev::Notice{Msg::of(MsgId::AutoInterrupted)}); // 実行中の step が次に止まる
  } else if (state_.load() == RunState::Running && session_.isAttached()) {
    session_.stepper().interrupt();
  }
}

// ---- 共通 ----

void Debugger::setState(RunState s) {
  bool att = session_.isAttached();
  pid_t p = att ? session_.pid() : 0;
  bool changed = state_.load() != s || attached_.load() != att || pid_.load() != p;
  state_ = s; attached_ = att; pid_ = p;
  if (s != RunState::Stopped) stopInfo_ = StopInfo();
  if (changed) emit(ev::StateChanged{s, p});
}

void Debugger::finish(RequestId id, CommandResult r) {
  if (id == kAutocmdRequest) { autocmdLast_ = std::move(r); return; } // autocmd: emit せず捕獲（応答相関を汚さない）
  emit(ev::CommandFinished{id, std::move(r)});
}

void Debugger::finishOk(RequestId id, Msg m) {
  CommandResult r;
  r.ok = true; r.message = std::move(m);
  finish(id, std::move(r));
}

void Debugger::finishErr(RequestId id, Msg m) {
  CommandResult r;
  r.ok = false; r.message = std::move(m);
  finish(id, std::move(r));
}

void Debugger::detachSession() {
  // ack 待ち・join の間に来たクエリは待たせずに空を返させる。
  teardown_ = true;
  session_.detach();
  inbox_.advanceGeneration(); // これ以前に積まれた停止・終了・先読み進捗は古い対象のもの
  teardown_ = false;
  auto_.reset();
  stops_.reset();
  stopInfo_ = StopInfo();
  pendingNames_.clear(); pendingNameImgCount_ = 0; // 新しい対象へ前セッションの予約は持ち越さない
  autocmdSeen_.clear(); // 新しい対象では .ta2cmd を改めて適用できるように
  attached_ = false; pid_ = 0;
}

void Debugger::refreshLocked() {
  if (!session_.isAttached()) return;
  session_.refreshImages();
  session_.refreshAnnotations();
}

void Debugger::refresh() {
  if (teardown_.load() || jobs_.running()) return;
  std::lock_guard<std::mutex> lk(stateMu_);
  if (jobs_.running()) return;
  refreshLocked();
}

bool Debugger::evalSync(const AddrSpec& a, uint64_t& out, Msg& err) {
  if (a.isNumber()) { out = a.number(); return true; }
  Expression ex(session_);
  return ex.eval(a.expr(), out, err);
}

void Debugger::evalThen(RequestId id, const AddrSpec& a, EvalApply apply) {
  if (a.isNumber()) { apply(true, a.number(), Msg()); return; }
  if (!opts_.asyncEval || inAutocmd_) { // バッチ / autocmd 適用中: その場で同期評価して即適用（cont 前に張り切る）
    uint64_t v = 0; Msg e;
    bool ok = evalSync(a, v, e);
    apply(ok, v, e);
    return;
  }
  // 別スレッドで評価して UI を固めない（重い全イメージ探索は進捗つき・中止可）。
  if (!jobs_.start(id, a.expr(), std::move(apply))) finishErr(id, Msg::of(MsgId::ErrJobBusy));
}

// ロード後に解決しうる＝予約対象の式エラーか。未ロードのライブラリ（lib!name）か、どのイメージにも
// まだ無いシンボル／注釈名のみ。ロード済みなのに不在・曖昧・構文エラーは予約しない。
// Expression::fail() が ErrExprAt（文字位置つき）でくるむので、入れ子の "error" も辿る。
bool Debugger::isReservableErr(const Msg& err) {
  if (err.id == MsgId::ErrExprNoLib || err.id == MsgId::ErrExprSymNotFound) return true;
  if (const MsgArg* a = err.find("error"))
    if (auto p = std::get_if<std::shared_ptr<Msg>>(&a->value))
      if (*p) return isReservableErr(**p);
  return false;
}

int Debugger::reserveName(const std::string& expr, BpKind kind, const WatchParams& w) {
  PendingNameInfo p;
  p.pid = ++pendingNameSeq_;
  p.expr = expr;
  p.kind = kind;
  p.watchSize = w.size; p.onRead = w.onRead; p.onWrite = w.onWrite;
  pendingNames_.push_back(std::move(p));
  pendingNameImgCount_ = session_.images().images().size(); // 次に dlopen が起きるまで再評価しない
  return pendingNameSeq_;
}

int Debugger::applyPendingNames() {
  if (pendingNames_.empty()) return 0;
  size_t n = session_.images().images().size();
  if (n == pendingNameImgCount_) return 0; // イメージ構成が不変＝解決状況も不変（全走査の無駄打ち回避）
  pendingNameImgCount_ = n;
  int applied = 0;
  std::vector<PendingNameInfo> still;
  for (auto& p : pendingNames_) {
    uint64_t addr = 0; Msg e;
    if (!evalSync(AddrSpec(p.expr), addr, e)) { still.push_back(std::move(p)); continue; } // まだ解決できない
    const Breakpoint* bp = bps_.addKind(p.kind, addr, /*enabled=*/true, p.watchSize, p.onRead, p.onWrite);
    if (bp) applied++;
    else    still.push_back(std::move(p)); // HW スロット不足等 → 次の dlopen で再挑戦
  }
  pendingNames_.swap(still);
  return applied;
}

// スクリプト行の正規化（v1 main.cpp normalizeScriptLine と同一規則）。前後空白除去、行頭 '#'（行まるごと）
// と行末（直前が空白の）'#' コメント除去（'#<数字>' と語中 # は残す）、先頭 ':' 許容。空なら ""。
static std::string normalizeScriptLine(const std::string& raw) {
  size_t a = raw.find_first_not_of(" \t"); if (a == std::string::npos) return "";
  size_t b = raw.find_last_not_of(" \t");
  std::string line = raw.substr(a, b - a + 1);
  if (line[0] == '#') return "";
  for (size_t i = 1; i < line.size(); i++) {
    if (line[i] != '#') continue;
    if (line[i - 1] != ' ' && line[i - 1] != '\t') continue;
    if (i + 1 < line.size() && line[i + 1] >= '0' && line[i + 1] <= '9') continue;
    size_t cut = line.find_last_not_of(" \t", i - 1);
    line = (cut == std::string::npos) ? std::string() : line.substr(0, cut + 1);
    break;
  }
  if (line.empty()) return "";
  if (line[0] == ':') line = line.substr(1);
  return line;
}

// 1 行の .ta2cmd を適用。フック設定時（ta2ai/ta2tui/ta2mcp）は任意コマンド（parseOnly→execInline）。
// 未設定時は engine 直接操作（対応は b/bh/w/ann/memo のみ）にフォールバックする。
bool Debugger::applyAutocmdLine(const std::string& line) {
  if (autocmdHook_) return autocmdHook_(line); // option B: フロントが parseOnly して execInline
  size_t sp = line.find_first_of(" \t");
  std::string cmd = (sp == std::string::npos) ? line : line.substr(0, sp);
  std::string arg; // コマンド後ろ（前後空白除去）
  if (sp != std::string::npos) {
    size_t s = line.find_first_not_of(" \t", sp);
    if (s != std::string::npos) { size_t e = line.find_last_not_of(" \t"); arg = line.substr(s, e - s + 1); }
  }
  auto setBp = [&](BpKind kind, const std::string& expr, const WatchParams& w) -> bool {
    if (expr.empty()) return false;
    uint64_t addr = 0; Msg e;
    if (evalSync(AddrSpec(expr), addr, e)) {
      return bps_.addKind(kind, addr, /*enabled=*/true, w.size, w.onRead, w.onWrite) != nullptr; // addKind が HW 同期も行う
    }
    if (!AddrSpec(expr).isNumber() && isReservableErr(e)) { reserveName(expr, kind, w); return true; } // 依存未ロード等 → 予約
    return false;
  };
  if (cmd == "b")  return setBp(BpKind::Soft, arg, WatchParams{});
  if (cmd == "bh") return setBp(BpKind::HwExec, arg, WatchParams{});
  if (cmd == "w") {
    // w <expr> [size] [r|w|rw]
    std::vector<std::string> toks; { std::string cur; for (char ch : arg) { if (ch==' '||ch=='\t') { if(!cur.empty()){toks.push_back(cur);cur.clear();} } else cur.push_back(ch);} if(!cur.empty()) toks.push_back(cur); }
    if (toks.empty()) return false;
    WatchParams w; // 既定 size=8, write
    if (toks.size() >= 2) { int sz = atoi(toks[1].c_str()); if (sz==1||sz==2||sz==4||sz==8) w.size = sz; }
    if (toks.size() >= 3) { std::string m = toks[2]; w.onRead = (m.find('r')!=std::string::npos); w.onWrite = (m.find('w')!=std::string::npos); if(!w.onRead&&!w.onWrite) w.onWrite=true; }
    return setBp(BpKind::Watch, toks[0], w);
  }
  if (cmd == "ann" || cmd == "memo") {
    size_t comma = arg.find(',');
    if (comma == std::string::npos) return false;
    std::string expr = arg.substr(0, comma);
    std::string text = arg.substr(comma + 1);
    // 前後空白を落とす
    auto trim = [](std::string s){ size_t a=s.find_first_not_of(" \t"); if(a==std::string::npos) return std::string(); size_t b=s.find_last_not_of(" \t"); return s.substr(a,b-a+1); };
    expr = trim(expr);
    uint64_t addr = 0; Msg e;
    if (!evalSync(AddrSpec(expr), addr, e)) return false;
    const Image* im = session_.images().byAddress(addr);
    if (!im) return false;
    Msg err;
    if (cmd == "ann") { std::string nm = trim(text); if (nm.empty()) return false; return session_.annotations().setName(*im, addr, nm, err); }
    return session_.annotations().setMemo(*im, addr, text, err); // memo は前後空白を保つ（trim しない）
  }
  return false; // 非対応コマンドは無視
}

// 新規ロードのイメージ（UUID でデデュープ）に commands/<UUID>.ta2cmd があれば中身を適用。返り値=適用件数。
int Debugger::applyAutocmdCommands() {
  if (!autocmd_.load() || !session_.isAttached()) return 0;
  refreshLocked(); // parseOnly は refresh を呼ばない（ロック保持中）。ここで一度だけ最新化する。
  int total = 0;
  for (const auto& im : session_.images().images()) {
    std::string uid = BreakpointService::uuidHexOf(im);
    if (uid.empty()) continue;
    if (!autocmdSeen_.insert(uid).second) continue;   // 既に処理済み
    std::string path = Annotations::commandPathFor(im);
    if (path.empty()) continue;
    std::ifstream f(path);
    if (!f) continue;                                  // 規約ファイルが無い＝何もしない
    std::string ln;
    while (std::getline(f, ln)) {
      std::string line = normalizeScriptLine(ln);
      if (line.empty()) continue;
      autocmdLast_ = CommandResult{}; // execInline が exec 結果を入れる。未到達（parse 失敗等）なら空のまま
      if (applyAutocmdLine(line)) { total++; continue; }
      // 適用できなかった行を 1 行通知。exec まで到達して失敗していれば理由を添える。
      if (!autocmdLast_.message.empty())
        emit(ev::Notice{Msg::of(MsgId::NoticeAutocmdFailed).str("line", line).sub("reason", autocmdLast_.message)});
      else
        emit(ev::Notice{Msg::of(MsgId::NoticeAutocmdSkipped).str("line", line)});
    }
  }
  return total;
}

// 疑似関数呼び出しの決着。戻り番地トラップ到達=戻り値を finish、それ以外の停止=中断して finishErr。
// どちらも呼び出し前の状態へ復元し、止めた他スレッドを戻し、スクラッチを解放する。消費したら true。
bool Debugger::resolvePendingCall() {
  if (!pendingCall_.active) return false;
  Arch& a = session_.target().arch();
  thread_act_t T = pendingCall_.thread;
  uint64_t pc = session_.stepper().stopPc();
  bool atReturn = (session_.stepper().stopThread() == T && pc == pendingCall_.retTrap);

  CommandResult r;
  if (atReturn) {
    uint64_t ret = a.returnValueReg(session_.stepper().stopState().data()); // 復元前に読む（rax/x0）
    r.ok = true; r.value = ret;
    r.message = Msg::of(MsgId::CallResult).str("call", pendingCall_.label)
                    .hex("ret", ret).num("dec", (int64_t)ret);
  } else {
    r.ok = false;
    r.message = Msg::of(MsgId::ErrCallInterrupted).str("call", pendingCall_.label).hex("pc", pc);
  }
  // 後片付け（命中済みならトラップは onException が除去済み。未命中なら外す）。
  session_.stepper().disarmTempBreak(pendingCall_.retTrap);
  // 呼び出し前の全レジスタへ復元（PC 含む。stopExc_ もクリア＝元のクリーンな停止へ戻す）。
  session_.stepper().setStopState(pendingCall_.saved.data());
  // 止めた他スレッドを戻す（タスクは停止中なので実際に走り出すのは次の cont から）。
  for (thread_act_t t : pendingCall_.suspended) session_.target().resumeThread(t);
  session_.target().freeScratch(pendingCall_.retTrap, pendingCall_.scratchSize);

  RequestId reqId = pendingCall_.request;
  pendingCall_ = PendingCall{};
  // 状態は呼び出し前から Stopped のまま・stopInfo_ も元のまま。新たな停止イベントは出さない
  //（ユーザから見れば元の停止位置のまま、call の結果だけが返る）。
  finish(reqId, std::move(r));
  return true;
}

// autocmd の文脈で parseOnly が捕獲した Command をその場で同期実行する。
// resume/ライフサイクル系は適用しない（直後に自分で cont するため二重 resume になる）。
bool Debugger::execInline(Command& c) {
  bool blocked = std::visit([](auto& x) -> bool {
    using T = std::decay_t<decltype(x)>;
    return std::is_same_v<T, cmd::Attach>   || std::is_same_v<T, cmd::Launch>   ||
           std::is_same_v<T, cmd::Restart>  || std::is_same_v<T, cmd::Detach>   ||
           std::is_same_v<T, cmd::Continue> || std::is_same_v<T, cmd::StepInto> ||
           std::is_same_v<T, cmd::StepOver> || std::is_same_v<T, cmd::Auto>;
  }, c);
  if (blocked) return false; // autocmdLast_ は空のまま＝呼び出し側が「skipped」として通知
  bool prev = inAutocmd_; inAutocmd_ = true;
  std::visit([this](auto& x) { exec(kAutocmdRequest, x); }, c); // finish(kAutocmdRequest) が autocmdLast_ に捕獲
  inAutocmd_ = prev;
  return autocmdLast_.ok;
}

} // namespace engine
} // namespace ta2
