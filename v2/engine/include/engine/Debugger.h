#pragma once

// L2 Facade/API（ta2engine）: ヘッドレスなデバッガ本体の唯一の公開窓口（設計書 §6.1 / §7）。
//   - コマンドは非同期投入（post）。結果は公開イベント CommandFinished{RequestId, CommandResult}。
//   - 参照は同期クエリ（L1 の構造化結果を公開形で返す）。どのスレッドからでも呼べる。
//   - 出来事は IEventSink へ（StateChanged / Stopped / TargetExited / BreakpointsChanged /
//     ImagesChanged / Progress / CommandFinished / Notice）。
// TargetSession と各サービス（BreakpointService / AutoRunner / JobRunner / StopProcessor）を所有する。
// UI（端末・ANSI・言語カタログ）には依存しない。文はすべて Msg。
//
// スレッドモデル（EngineOptions::threaded）:
//   threaded = true : Debugger がエンジンスレッドを持ち、受信箱（EngineInbox）をそこで処理する。
//   threaded = false: インライン実行。呼び出し側が pump() / pumpWait() を呼んだスレッドで処理する。
// どちらも処理の実体（processItem）は同じ。対象の論理状態は stateMu_ で直列化する:
//   - 受信箱の 1 件の処理と各クエリは stateMu_ を取る（L1 の遅延キャッシュ＝デマングル・DWARF 行・
//     注釈の読み直しがクエリでも書き込みになるので、共有ロックではなく排他にしている）。
//   - L1 の内部スレッドは受信箱へ積むだけで stateMu_ を取らない（SessionSink の約束）。
//   - 公開イベントは stateMu_ を放してから配る（購読側がクエリを呼んでもデッドロックしない）。
//   - 対象を手放す間（例外スレッドの ack 待ち・内部スレッドの join）は teardown_ を立て、
//     その間に来たクエリは待たずに空を返す（§12 のデッドロック / 固着の緩和）。
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <sys/types.h>

#include "base/Msg.h"
#include "core/TargetSession.h"
#include "engine/AutoRunner.h"
#include "engine/BreakpointService.h"
#include "engine/Command.h"
#include "engine/EngineInbox.h"
#include "engine/Event.h"
#include "engine/JobRunner.h"
#include "engine/StopProcessor.h"
#include "engine/Types.h"

namespace ta2 {
namespace engine {

class Debugger {
public:
  explicit Debugger(EngineOptions opts = EngineOptions());
  // ジョブ中止 → エンジンスレッド停止 → detach（dtrace 停止 → 先読み停止 → 終了監視停止 →
  // 例外スレッドへ Detach を渡して ack 待ち → 例外ポート復元）。
  ~Debugger();

  Debugger(const Debugger&) = delete;
  Debugger& operator=(const Debugger&) = delete;

  const EngineOptions& options() const { return opts_; }

  // ---- イベント購読 ----
  SubscriptionId subscribe(IEventSink* sink);
  void unsubscribe(SubscriptionId id);

  // ---- コマンド（非同期。結果は CommandFinished{RequestId, ...} で届く） ----
  RequestId post(Command cmd);
  // 走行中ジョブ（シンボル探索）を中止する。v1 の ESC。id=0 は「いま走っているジョブ」。
  void cancel(RequestId id = 0);
  // v1 の Ctrl+C。auto 中なら auto 中断、Running なら割り込み停止、Stopped / Idle なら無視。
  void interrupt();

  // ---- インライン実行（threaded=false のときだけ有効。単一スレッドから呼ぶ。onEvent からの再入は不可） ----
  // 受信箱にあるものを全部処理する。処理した件数を返す。
  size_t pump();
  // 最大 timeoutMs（<0 は無期限）待って、来たものを全部処理する。1 件も来なければ false。
  bool pumpWait(int timeoutMs);

  // コマンド実行前の境界で行う最新化（v1 runCommand 冒頭の refreshImages + refreshAnnotations）。
  // テキストコマンドのうちクエリだけで済むもの（:img / :syms など）の前に CommandInterpreter が呼ぶ。
  // ジョブ走行中・未アタッチなら何もしない。
  void refresh();

  // ---- クエリ（同期・どのスレッドからでも可） ----
  RunState state() const { return state_.load(); }
  bool attached() const { return attached_.load(); }
  pid_t pid() const { return pid_.load(); }
  bool canRestart();                     // :run で起動した対象があるか（R キーの可否）
  bool intelSyntax() const { return intel_.load(); }
  // dylib ロード時の commands/<UUID>.ta2cmd 自動適用の ON/OFF（:autocmd / --no-autocmd 用）。
  bool autocmdEnabled() const { return autocmd_.load(); }
  void setAutocmd(bool on) { autocmd_.store(on); }
  // autocmd の 1 行を「任意コマンド」として適用するフック（フロントが parseOnly→execInline で実装）。
  // 未設定なら engine 直接適用（b/bh/w/ann/memo のみ）にフォールバックする。適用できたら true を返す。
  void setAutocmdHook(std::function<bool(const std::string&)> h) { autocmdHook_ = std::move(h); }
  // autocmd の文脈で、parseOnly が捕獲した Command をその場で同期実行する（inbox 不経由・ロック保持前提）。
  // resume/ライフサイクル系（continue/step/restart/detach 等）は適用せず false を返す。
  bool execInline(Command& c);
  ArchInfo arch();
  StopInfo stopInfo();                   // 直近の確定停止（Stopped 以外では既定値）
  std::vector<ThreadInfo> threads();     // tid 昇順
  RegistersSnapshot registers(ThreadId t = 0);
  bool readRegister(const std::string& name, uint64_t& out, ThreadId t = 0);
  // 式を同期評価する（:anchor の値取得など表示側の軽い評価用）。停止中のみ意味を持つ。成功で true。
  bool evalExpr(const std::string& expr, uint64_t& out);
  VectorRegisters vectorRegisters(ThreadId t = 0);
  DebugRegisters debugRegisters(ThreadId t = 0);
  // addr=0 なら表示スレッドの PC から。ブレイク命令は元命令で見せる。
  DisasmResult disassemble(uint64_t addr, int count, DisasmOptions o = DisasmOptions(), ThreadId t = 0);
  // top の insns 命令前のアドレス（上スクロール用。v1 disasmBack）。同期できなければ top。
  uint64_t disasmBack(uint64_t top, int insns);
  // renderTop から前方デコードして base の直前命令の先頭を返す（v1 prevInsnAddr。無ければ 0）。
  uint64_t insnBefore(uint64_t renderTop, uint64_t base);
  // a の次の命令アドレス（v1 nextInsnAddr。端なら a）。
  uint64_t insnAfter(uint64_t a);
  std::vector<FrameView> backtrace(ThreadId t = 0, bool fast = false);
  MemoryBlock readMemory(uint64_t addr, size_t len);
  bool examine(const std::string& spec, uint64_t addr, ExamineResult& out, Msg& err);
  bool classicDump(uint64_t addr, int bytes, ExamineResult& out, Msg& err);
  SymbolRef describe(uint64_t addr);
  std::string symbolName(uint64_t addr);
  bool sourceLine(uint64_t addr, SourceLoc& out);
  std::vector<BreakpointInfo> breakpoints();
  PendingInfo pendingBreakpoints();
  std::vector<ImageInfo> images();
  SegmentList segments(const std::string& image);       // 空 = 主実行ファイル
  // image 空 = 既定ライブラリ。filter は表示名 + マングル名への部分一致（大小無視）。limit=0 は無制限。
  SymbolPage symbols(const std::string& image, const std::string& filter, size_t limit = 0);
  AnnotationList annotations(const std::string& image); // 空 = 主実行ファイル
  std::string defaultLib();
  SyscallWatchStatus syscallWatch();
  JobStatus job() const { return jobs_.status(); }
  WarmStatus symbolWarming();
  static std::vector<ProcessInfo> processes();          // ピッカー用
  static bool syscallNames(const std::string& filter, SyscallNameList& out, Msg& err);

private:
  using EvalApply = JobRunner::Apply;

  // ---- 受信箱の処理 ----
  void engineLoop();
  void processItem(InboxItem& item);   // stateMu_ を取って handleItem → 放してからイベント配信
  void handleItem(InboxItem& item);
  void handleCommand(RequestId id, Command& c);
  void handleRawStop(const RawStop& raw);
  void handleTargetExited();
  void handleJobDone();
  void handleInterrupt();

  // ---- 共通 ----
  void emit(DebugEvent ev);
  void flushEvents();
  void setState(RunState s);
  void finish(RequestId id, CommandResult r);
  void finishOk(RequestId id, Msg m = Msg());
  void finishErr(RequestId id, Msg m);
  void detachSession();                // session_.detach() + 世代を進める + 付随状態の初期化
  void refreshLocked();
  void evalThen(RequestId id, const AddrSpec& a, EvalApply apply);
  bool evalSync(const AddrSpec& a, uint64_t& out, Msg& err);
  // 未ロードのライブラリのシンボル／注釈名を b/bh/w に渡されたとき予約する（v1 reserveNameBp）。返り値=予約番号。
  int reserveName(const std::string& expr, BpKind kind, const WatchParams& w);
  // 式エラーが「未ロードゆえ未解決」系か（ロード後に解決しうる＝予約対象）。構文エラー等は false。
  static bool isReservableErr(const Msg& err);
  // 予約のうち、いま式が解決できるものを張る（v1 applyPendingNameBreakpoints）。返り値=今回張れた件数。
  // イメージ構成が増えたときだけ再評価する。handleRawStop（停止・dlopen 内部停止）から呼ぶ。
  int applyPendingNames();
  // dylib ロード時: 新規ロードのイメージ UUID に commands/<UUID>.ta2cmd があれば中身を適用する
  // （b/bh/w/ann/memo を engine 直接操作で。cont 前に呼ぶので初回呼び出し前に武装）。返り値=適用件数。
  int applyAutocmdCommands();
  bool applyAutocmdLine(const std::string& line); // 1 行適用。対応コマンドを適用できたら true。
  static Msg exprError(const Msg& err) { return Msg::of(MsgId::ErrExpr).sub("error", err); }
  bool stoppedLocked() { return state_.load() == RunState::Stopped && session_.isAttached() && session_.stepper().stopped(); }
  // 表示スレッド t（0=停止スレッド）のスレッド状態。停止中でなければ nullptr。
  const uint8_t* viewState(ThreadId t, std::vector<uint8_t>& buf);
  bool doLaunch(const std::vector<std::string>& args, bool restoreSaved, Msg& msg, bool keepRoot = false);
  void withBreakId(RequestId id, const BpRef& ref, std::function<void(int)> fn);
  void resume(RequestId id, StopProcessor::Resume how);

  // ---- コマンドの実体（v1 runCommand / doAttach / doLaunch / doRestart ほか） ----
  void exec(RequestId id, cmd::Attach& c);
  void exec(RequestId id, cmd::Launch& c);
  void exec(RequestId id, cmd::Restart& c);
  void exec(RequestId id, cmd::Detach& c);
  void exec(RequestId id, cmd::Continue& c);
  void exec(RequestId id, cmd::StepInto& c);
  void exec(RequestId id, cmd::StepOver& c);
  void exec(RequestId id, cmd::Auto& c);
  void exec(RequestId id, cmd::AddBreakpoint& c);
  void exec(RequestId id, cmd::RemoveBreakpoint& c);
  void exec(RequestId id, cmd::ToggleEnabled& c);
  void exec(RequestId id, cmd::ToggleBreakpointAt& c);
  void exec(RequestId id, cmd::RebuildBreakpoint& c);
  void exec(RequestId id, cmd::SaveBreakpoints& c);
  void exec(RequestId id, cmd::SetRegister& c);
  void exec(RequestId id, cmd::WriteMemory& c);
  void exec(RequestId id, cmd::WriteValue& c);
  void exec(RequestId id, cmd::FillMemory& c);
  void exec(RequestId id, cmd::DumpToFile& c);
  void exec(RequestId id, cmd::LoadFromFile& c);
  void exec(RequestId id, cmd::SetAnnotation& c);
  void exec(RequestId id, cmd::RemoveAnnotation& c);
  void exec(RequestId id, cmd::AutoAnnotate& c);
  void exec(RequestId id, cmd::SetDefaultLib& c);
  void exec(RequestId id, cmd::SyscallWatch& c);
  void exec(RequestId id, cmd::SyscallWatchOff& c);
  void exec(RequestId id, cmd::SyscallStop& c);
  void exec(RequestId id, cmd::SyscallStopOff& c);
  void exec(RequestId id, cmd::Evaluate& c);
  void exec(RequestId id, cmd::Describe& c);
  void exec(RequestId id, cmd::Examine& c);
  void exec(RequestId id, cmd::SetDisasmSyntax& c);
  void exec(RequestId id, cmd::ScanNonZero& c);
  void exec(RequestId id, cmd::RestoreText& c);
  void exec(RequestId id, cmd::Call& c);
  void exec(RequestId id, cmd::StructDump& c);
  void exec(RequestId id, cmd::TypeList& c);
  void exec(RequestId id, cmd::WhatIs& c);
  void exec(RequestId id, cmd::StrDump& c);
  void exec(RequestId id, cmd::MapWalk& c);
  void exec(RequestId id, cmd::VecDump& c);
  void exec(RequestId id, cmd::FuncSize& c);

  EngineOptions opts_;
  // メンバの並び = 生成順。inbox_ は session_（SessionSink& を握る）より先、サービスは session_ の後。
  EngineInbox inbox_;
  TargetSession session_;
  BreakpointService bps_;
  AutoRunner auto_;
  StopProcessor stops_;
  JobRunner jobs_;

  std::mutex stateMu_;                 // 対象の論理状態（session_ 以下）を直列化
  std::atomic<bool> teardown_{false};  // 対象を手放し中（クエリは待たずに空を返す）
  std::atomic<RunState> state_{RunState::Idle};
  std::atomic<bool> attached_{false};
  std::atomic<pid_t> pid_{0};
  std::atomic<bool> intel_{false};     // 逆アセンブル記法（v1 Disassembler::setIntelSyntax の静的フラグ）
  std::atomic<RequestId> nextRequest_{1};
  StopInfo stopInfo_;                  // 直近の確定停止（stateMu_ 下）
  std::vector<std::string> launchArgs_;// 直近に :run で起動した対象の引数（再起動用）
  bool launchKeepRoot_ = false;        // 直近 launch の keepRoot（runroot）。:restart で引き継ぐ
  std::vector<InboxItem> deferred_;    // ジョブ走行中に来た RawStop / TargetExited（ジョブ完了後に処理）
  std::vector<PendingNameInfo> pendingNames_; // 名前で予約した未解決ブレイク（未ロード待ち）
  int pendingNameSeq_ = 0;             // 予約番号の採番
  size_t pendingNameImgCount_ = 0;     // 直近に再評価したときのイメージ数（増えた時だけ再評価）
  std::atomic<bool> autocmd_{true};    // dylib ロード時 commands/<UUID>.ta2cmd 自動適用（opts_.autocmd 初期値・:autocmd 切替）
  std::set<std::string> autocmdSeen_;  // 適用済みイメージ UUID（二重適用防止。新セッションで clear）
  // 疑似関数呼び出し（call コマンド）の進行中状態。戻り番地トラップ到達（または異常停止）で決着する。
  struct PendingCall {
    bool active = false;
    RequestId request = 0;
    thread_act_t thread = 0;              // 呼び出しに使う停止スレッド
    uint64_t retTrap = 0;                 // スクラッチ戻り番地（命中で完了）
    size_t scratchSize = 0;               // スクラッチページの大きさ（解放用）
    std::vector<uint8_t> saved;           // 呼び出し前のスレッド状態（完了・中断時に復元）
    std::vector<thread_act_t> suspended;  // call 中に止めた他スレッド（決着時に再開）
    std::string label;                    // 表示用 "foo(1, 2)"
  };
  PendingCall pendingCall_;
  // 戻り番地トラップ到達=戻り値を返して finish、それ以外の停止=中断して finishErr。どちらも状態を復元する。
  // 決着できたら true（この停止は消費済み＝通常の停止処理をスキップ）。
  bool resolvePendingCall();

  std::function<bool(const std::string&)> autocmdHook_; // 任意コマンド適用フック（フロントが parseOnly→execInline）
  bool inAutocmd_ = false;             // autocmd 適用中（evalThen を強制同期にする＝cont 前に張り切る）
  CommandResult autocmdLast_;          // execInline 中の最後の exec 結果（finish(kAutocmdRequest) が捕獲）
  static constexpr RequestId kAutocmdRequest = 0; // autocmd の exec に渡す番兵 id（実 id は nextRequest_{1} 始まり）

  std::mutex outMu_;                   // outbox_
  std::vector<DebugEvent> outbox_;     // 配信待ちの公開イベント
  std::mutex subMu_;                   // sinks_
  std::vector<std::pair<SubscriptionId, IEventSink*>> sinks_;
  SubscriptionId nextSub_ = 1;

  std::thread engine_;
  std::atomic<bool> quit_{false};
};

} // namespace engine
} // namespace ta2
