// L3 Presentation: ta2mcp — MCP(Model Context Protocol) サーバ正面（第4のレンダラ）。
// ta2ai と同じヘッドレス Debugger + CommandInterpreter を駆動し、結果を stdout ではなく
// JSON-RPC 2.0（stdio・改行区切り）で返す。AI クライアントが「スクリプトを書く」のではなく
// 構造化ツール呼び出しでデバッグできるようにするのが目的（設計書 §7.5 の発展）。
//
// ツール:
//   セッション/実行: launch / attach / detach / restart / cont / step_into / step_over /
//                     auto / interrupt / wait  … いずれも停止を StopInfo の構造化 JSON で返す。
//                     実行系は timeout_sec（既定 30s, 0=無期限）を取り、超過で対象を強制割り込み
//                     停止して timedOut=true と停止位置を返す（意図しない無限ループの安全弁）。
//   検査:            state / registers / backtrace / disassemble / read_memory / symbol / eval /
//                     breakpoints / images / segments / stop_info
//   ブレイク:         set_breakpoint / set_watchpoint / toggle_breakpoint / delete_breakpoint
//   汎用:            exec（任意の 1 行。テキスト出力）/ list_commands（機械可読な全コマンド目録）
//
// 重要: stdout には JSON-RPC メッセージ以外を一切出さない。エンジン出力はバッファに集める。
// 自作プログラム専用。
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

#include <unistd.h>

#include "base/Json.h"
#include "core/SymbolRef.h"
#include "engine/CommandInterpreter.h"
#include "engine/Debugger.h"
#include "engine/Event.h"
#include "i18n/Translator.h"
#include "ui/TextReport.h"

using namespace ta2;
using namespace ta2::engine;
using J = ta2::json::Value;

namespace {

// ---- エンジンイベント受け（ta2ai の BatchSink と同型） ----
struct McpSink : IEventSink {
  std::unordered_map<RequestId, CommandResult> finished;
  bool sawStop = false, sawExit = false;
  StopInfo stop;
  std::vector<Msg> notices;

  void onEvent(const DebugEvent& ev) override {
    if (auto e = std::get_if<ev::CommandFinished>(&ev)) finished[e->request] = e->result;
    else if (auto s = std::get_if<ev::Stopped>(&ev)) { sawStop = true; stop = s->info; }
    else if (std::get_if<ev::TargetExited>(&ev)) sawExit = true;
    else if (auto n = std::get_if<ev::Notice>(&ev)) notices.push_back(n->message);
  }
};

// ヘッドレス Debugger をインラインで駆動する。ta2ai の BatchApp と同じ骨格だが、テキスト整形は
// せず、構造化クエリを呼び出し側（ツールハンドラ）が JSON 化する。exec だけは TextReport を使う。
class McpEngine {
public:
  enum class Outcome { Stopped, Exited, TimedOut, Error };

  // batch() を土台に、dlopen 追従フックだけ有効化する。これで未ロードのライブラリのシンボル／注釈名に
  // 張った予約ブレイクが、ロードされた瞬間（そのコードを実行する前）に自動装着される。バッチ既定は
  // notifier=false（次の停止まで張らない）だが、MCP は AI が対話駆動するので即時装着の方が使いやすい。
  static EngineOptions mcpOptions() {
    EngineOptions o = EngineOptions::batch();
    o.dyldNotifier = true;
    return o;
  }
  McpEngine()
    : dbg_(mcpOptions()), tr_(loadCatalog(detectLocaleLang()), detectLocaleLang()),
      interp_(dbg_), report_(tr_, dbg_, "ta2mcp") {
    sub_ = dbg_.subscribe(&sink_);
    // autocmd（dylib ロード時の .ta2cmd）を任意コマンドとして適用: parseOnly で捕獲し execInline で同期実行。
    dbg_.setAutocmdHook([this](const std::string& line) -> bool {
      ParsedCommand p = interp_.parseOnly(line, FrontEndKind::Batch);
      if (!p.ok || !p.hasCommand) return false; // 解釈不可／表示専用コマンドは適用対象外
      return dbg_.execInline(p.command);
    });
  }
  ~McpEngine() { dbg_.unsubscribe(sub_); }

  Debugger& dbg() { return dbg_; }
  Translator& tr() { return tr_; }
  bool quitRequested() const { return quit_; }

  // ---- exec: 任意の 1 行をテキスト出力で返す（ta2ai 相当。エスケープハッチ） ----
  std::vector<std::string> runText(const std::string& raw) {
    out_.clear();
    ParseResult pr = interp_.execute(raw, FrontEndKind::Batch);
    if (pr.kind == ParseResult::Empty) return out_;
    emit1("ta2> " + pr.line);
    switch (pr.kind) {
      case ParseResult::Error: emit1(tr_.tr(pr.error)); break;
      case ParseResult::Ui: handleUi(pr.action); break;
      case ParseResult::Posted: {
        CommandResult res = waitFinished(pr.request);
        emit(report_.commandResult(res));
        handleFollowup(pr.action, res);
        drainNotices();
        if (pr.spec && (pr.spec->flags & CommandSpec::Resumes) && res.ok) {
          Outcome oc = waitStop(0); // exec は無期限（timeout は timeout コマンド無しの素の動作）
          if (oc == Outcome::Exited) emit1(tr_.tr(Msg::of(MsgId::UiTargetExited)));
          else if (oc == Outcome::Stopped) emit(report_.stopReport(sink_.stop, dbg_.backtrace()));
        }
        break;
      }
      default: break;
    }
    return out_;
  }

  // ---- 構造化ツール用: コマンドを 1 本実行して CommandResult を得る（テキスト整形しない） ----
  struct Exec { bool ok = false; bool posted = false; ParseResult::Kind kind = ParseResult::Empty;
                const CommandSpec* spec = nullptr; UiAction action; CommandResult result; std::string error; };
  Exec execCmd(const std::string& line) {
    Exec e;
    ParseResult pr = interp_.execute(line, FrontEndKind::Batch);
    e.kind = pr.kind; e.spec = pr.spec; e.action = pr.action;
    if (pr.kind == ParseResult::Error) { e.error = tr_.tr(pr.error); return e; }
    if (pr.kind == ParseResult::Posted) {
      e.posted = true;
      e.result = waitFinished(pr.request);
      e.ok = e.result.ok;
      if (!e.ok) e.error = tr_.tr(e.result.message);
      return e;
    }
    e.ok = true; // Ui / Empty
    return e;
  }

  // 式を同期評価して数値を得る（"p <expr>" 経由。バッチは同期評価）。
  bool evalExpr(const std::string& expr, uint64_t& out, std::string& err) {
    Exec e = execCmd("p " + expr);
    if (!e.ok) { err = e.error.empty() ? ("式を評価できません: " + expr) : e.error; return false; }
    if (!e.result.value) { err = "式が値を返しません: " + expr; return false; }
    out = *e.result.value; return true;
  }

  // 停止系コマンドを実行し、停止 / 終了 / タイムアウトまで待つ。
  Outcome runResuming(const std::string& line, double timeoutSec, std::string& err) {
    Exec e = execCmd(line);
    if (e.kind == ParseResult::Error || (e.posted && !e.ok)) { err = e.error; return Outcome::Error; }
    if (e.kind == ParseResult::Posted && e.spec && (e.spec->flags & CommandSpec::Resumes))
      return waitStop(timeoutSec);
    if (e.kind == ParseResult::Ui && e.action.kind == UiAction::WaitForStop)
      return waitStop(timeoutSec);
    return Outcome::Stopped; // 走らせないコマンド（既に停止 or 即完了）
  }

  // interrupt してから停止を拾う（interrupt ツール用）。
  Outcome interruptAndWait(double timeoutSec) {
    dbg_.interrupt();
    return waitStop(timeoutSec);
  }

  const StopInfo& lastStop() const { return sink_.stop; }

private:
  // 停止 or 対象終了まで待つ。timeoutSec>0 で、超過時は interrupt() して停止を拾い TimedOut を返す。
  Outcome waitStop(double timeoutSec) {
    using clock = std::chrono::steady_clock;
    sink_.sawStop = sink_.sawExit = false;
    bool useTimeout = timeoutSec > 0;
    auto deadline = clock::now() + std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(timeoutSec));
    while (!sink_.sawStop && !sink_.sawExit) {
      int ms = -1;
      if (useTimeout) {
        auto remain = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - clock::now()).count();
        if (remain <= 0) {              // 期限超過＝走り続けている（無限ループの疑い）→ 強制停止
          dbg_.interrupt();
          while (!sink_.sawStop && !sink_.sawExit) if (!dbg_.pumpWait(3000)) break;
          drainNotices();
          return Outcome::TimedOut;
        }
        ms = (int)remain;
      }
      if (!dbg_.pumpWait(ms)) continue; // 何も来なければ残り時間を再評価（超過で上の分岐へ）
    }
    drainNotices();
    return sink_.sawExit ? Outcome::Exited : Outcome::Stopped;
  }

  CommandResult waitFinished(RequestId id) {
    while (sink_.finished.find(id) == sink_.finished.end())
      if (!dbg_.pumpWait(5000)) break;
    auto it = sink_.finished.find(id);
    CommandResult r = (it == sink_.finished.end()) ? CommandResult{} : it->second;
    if (it != sink_.finished.end()) sink_.finished.erase(it);
    return r;
  }

  void drainNotices() {
    for (auto& m : sink_.notices) { std::string s = tr_.tr(m); if (!s.empty()) emit1(s); }
    sink_.notices.clear();
  }

  // ---- exec のテキスト整形（ta2ai と同じ。out_ に集める） ----
  void emit(const std::vector<std::string>& lines) { for (const auto& l : lines) out_.push_back(l); }
  void emit1(const std::string& l) { out_.push_back(l); }

  void handleFollowup(const UiAction& a, const CommandResult& res) {
    switch (a.kind) {
      case UiAction::ShowValue: {
        if (!res.value) break;
        uint64_t v = *res.value; char b[96];
        if (a.format == 'x') snprintf(b, sizeof(b), "0x%llx", (unsigned long long)v);
        else if (a.format == 'd') snprintf(b, sizeof(b), "%lld", (long long)v);
        else snprintf(b, sizeof(b), "0x%llx (%lld)", (unsigned long long)v, (long long)v);
        emit1(a.text + " = " + b);
        break;
      }
      case UiAction::ShowSymbol:
        if (!(res.where && res.where->hasImage)) emit1(tr_.tr(Msg::of(MsgId::UiSymNoneAt)));
        break;
      case UiAction::ShowExamine:
        if (auto ex = std::get_if<ExamineResult>(&res.payload)) emit(report_.examine(*ex));
        break;
      default: break;
    }
  }

  void handleUi(const UiAction& a) {
    switch (a.kind) {
      case UiAction::Quit: quit_ = true; break;
      case UiAction::ShowRegisters: emit(report_.registers(dbg_.registers())); break;
      case UiAction::ShowRegister: {
        uint64_t v = 0;
        if (dbg_.readRegister(a.text, v)) { char b[32]; snprintf(b, sizeof(b), "0x%llx", (unsigned long long)v); emit1(a.text + " = " + b); }
        else emit1(tr_.tr(Msg::of(MsgId::UiUnknownRegister).str("name", a.text)));
        break;
      }
      case UiAction::ShowVectorRegisters: emit(report_.vectorRegisters(dbg_.vectorRegisters(), a.text)); break;
      case UiAction::ShowDebugRegisters: emit(report_.debugRegisters(dbg_.debugRegisters())); break;
      case UiAction::ShowSyscallWatch: emit(report_.syscallWatch(dbg_.syscallWatch())); break;
      case UiAction::ShowSyscallStop: emit(report_.syscallStop(dbg_.syscallWatch())); break;
      case UiAction::ShowSyscallNames: {
        SyscallNameList ns; Msg err;
        if (Debugger::syscallNames(a.text, ns, err)) emit(report_.syscallNames(ns));
        else emit1(tr_.tr(err));
        break;
      }
      case UiAction::ShowBreakpoints: emit(report_.breakpoints(dbg_.breakpoints())); break;
      case UiAction::ShowImages: emit(report_.images(dbg_.images())); break;
      case UiAction::ShowSegments: emit(report_.segments(dbg_.segments(a.text))); break;
      case UiAction::ShowSymbols: emit(report_.symbols(dbg_.symbols(a.text, a.text2, 0))); break;
      case UiAction::ShowAnnotations: emit(report_.annotations(dbg_.annotations(a.text))); break;
      case UiAction::ShowHelp: emit(report_.help()); break;
      case UiAction::SetAutocmd:
        if (a.text == "on") dbg_.setAutocmd(true); else if (a.text == "off") dbg_.setAutocmd(false);
        emit1(tr_.tr(Msg::of(dbg_.autocmdEnabled() ? MsgId::UiAutocmdOn : MsgId::UiAutocmdOff))); break;
      case UiAction::PrintBacktrace:
        if (dbg_.state() == RunState::Stopped) emit(report_.backtrace(dbg_.backtrace()));
        else emit1(tr_.tr(Msg::of(MsgId::UiNotStopped)));
        break;
      case UiAction::WaitForStop: {
        if (dbg_.state() == RunState::Running) {
          Outcome oc = waitStop(0);
          if (oc == Outcome::Exited) emit1(tr_.tr(Msg::of(MsgId::UiTargetExited)));
          else if (oc == Outcome::Stopped) emit(report_.stopReport(sink_.stop, dbg_.backtrace()));
        } else emit1(tr_.tr(Msg::of(MsgId::UiNotRunning)));
        break;
      }
      default: emit1(tr_.tr(Msg::of(MsgId::UiCmdUnsupported))); break;
    }
  }

  Debugger dbg_;
  Translator tr_;
  CommandInterpreter interp_;
  McpSink sink_;
  ui::TextReport report_;
  SubscriptionId sub_ = 0;
  std::vector<std::string> out_;
  bool quit_ = false;
};

// ========================= 構造化 JSON シリアライザ =========================

std::string hx(uint64_t v) { char b[20]; snprintf(b, sizeof(b), "0x%llx", (unsigned long long)v); return b; }

const char* stopKindStr(StopKind k) {
  switch (k) {
    case StopKind::Entry: return "entry";
    case StopKind::Breakpoint: return "breakpoint";
    case StopKind::Watchpoint: return "watchpoint";
    case StopKind::Step: return "step";
    case StopKind::Interrupt: return "interrupt";
    case StopKind::Exception: return "exception";
    case StopKind::SyscallCatch: return "syscall_catch";
    case StopKind::Auto: return "auto";
    default: return "unknown";
  }
}
const char* autoStopStr(AutoStop a) {
  switch (a) {
    case AutoStop::Call: return "call";
    case AutoStop::Syscall: return "syscall";
    case AutoStop::Return: return "ret";
    case AutoStop::Limit: return "limit";
    case AutoStop::Interrupted: return "interrupted";
    default: return "none";
  }
}
const char* frameOriginStr(FrameOrigin o) {
  switch (o) {
    case FrameOrigin::Current: return "current";
    case FrameOrigin::Cfi: return "cfi";
    case FrameOrigin::EntryStack: return "entry_stack";
    case FrameOrigin::EntryLr: return "entry_lr";
    case FrameOrigin::FpChain: return "fp_chain";
    case FrameOrigin::StackScan: return "stack_scan";
    default: return "other";
  }
}
const char* insnKindStr(InsnKind k) {
  switch (k) {
    case InsnKind::Call: return "call";
    case InsnKind::Return: return "ret";
    case InsnKind::Syscall: return "syscall";
    default: return "other";
  }
}
const char* bpKindStr(BpKind k) { return k == BpKind::Soft ? "soft" : (k == BpKind::HwExec ? "hw" : "watch"); }

J jSym(const SymbolRef& s) {
  J o = J::object();
  o.set("hasImage", J::boolean(s.hasImage));
  if (s.hasImage) {
    o.set("image", J::string(s.image));
    o.set("imageOffset", J::string(hx(s.imageOffset)));
    if (s.hasSymbol) { o.set("symbol", J::string(s.symbol)); o.set("symbolOffset", J::integer((long long)s.symbolOffset)); }
    if (s.inStub) { o.set("stub", J::boolean(true)); if (!s.stubTarget.empty()) o.set("stubTarget", J::string(s.stubTarget)); }
    if (!s.memo.empty()) o.set("memo", J::string(s.memo));
  }
  std::string name = formatSymbolName(s); if (!name.empty()) o.set("name", J::string(name));
  std::string desc = formatDescribe(s);   if (!desc.empty()) o.set("describe", J::string(desc));
  return o;
}
J jSource(const SourceLoc& s) {
  J o = J::object();
  o.set("file", J::string(s.file));
  o.set("line", J::integer(s.line));
  if (!s.path.empty()) o.set("path", J::string(s.path));
  if (!s.text.empty()) o.set("text", J::string(s.text));
  return o;
}
J jSyscall(const SyscallCall& s) {
  J o = J::object();
  o.set("name", J::string(s.name));
  o.set("mach", J::boolean(s.mach));
  o.set("text", J::string(s.text()));
  J args = J::array();
  for (const auto& a : s.args) { J ao = J::object(); ao.set("value", J::string(hx(a.value))); if (!a.text.empty()) ao.set("text", J::string(a.text)); args.push(std::move(ao)); }
  o.set("args", std::move(args));
  return o;
}
J jBacktrace(McpEngine& eng, const std::vector<FrameView>& fs) {
  J a = J::array();
  for (const auto& f : fs) {
    J o = J::object();
    o.set("index", J::integer(f.index));
    o.set("pc", J::string(hx(f.pc)));
    o.set("sp", J::string(hx(f.sp)));
    o.set("fp", J::string(hx(f.fp)));
    o.set("sym", jSym(f.sym));
    o.set("origin", J::string(frameOriginStr(f.origin)));
    std::string note = eng.tr().tr(f.note); if (!note.empty()) o.set("note", J::string(note));
    a.push(std::move(o));
  }
  return a;
}
J jStop(McpEngine& eng, const StopInfo& si, bool withBacktrace) {
  J o = J::object();
  o.set("kind", J::string(stopKindStr(si.kind)));
  o.set("pc", J::string(hx(si.pc)));
  o.set("thread", J::integer(si.thread));
  o.set("where", jSym(si.where));
  if (si.source) o.set("source", jSource(*si.source));
  if (si.bpId >= 0) { J b = J::object(); b.set("id", J::integer(si.bpId)); b.set("hits", J::integer((long long)si.bpHits)); b.set("hw", J::boolean(si.bpHw)); o.set("breakpoint", std::move(b)); }
  if (si.watchId >= 0) { J w = J::object(); w.set("id", J::integer(si.watchId)); w.set("addr", J::string(hx(si.watchAddr))); w.set("hits", J::integer((long long)si.watchHits)); o.set("watch", std::move(w)); }
  if (si.exception) { J e = J::object(); e.set("exception", J::integer(si.exception)); e.set("code0", J::integer((long long)si.code0)); e.set("faultAddr", J::string(hx(si.faultAddr))); o.set("fault", std::move(e)); }
  if (!si.syscallCaught.empty()) o.set("syscallCaught", J::string(si.syscallCaught));
  std::string reason = eng.tr().tr(si.reason); if (!reason.empty()) o.set("reason", J::string(reason));
  if (si.syscall) o.set("syscall", jSyscall(*si.syscall));
  if (!si.callAnnotation.empty()) o.set("callAnnotation", J::string(si.callAnnotation));
  if (si.autoStop != AutoStop::None) { o.set("autoStop", J::string(autoStopStr(si.autoStop))); o.set("autoSteps", J::integer((long long)si.autoSteps)); }
  J notes = J::array();
  for (const auto& m : si.notes) { std::string t = eng.tr().tr(m); if (!t.empty()) notes.push(J::string(t)); }
  if (!notes.items().empty()) o.set("notes", std::move(notes));
  if (withBacktrace) o.set("backtrace", jBacktrace(eng, eng.dbg().backtrace()));
  return o;
}
J jRegisters(const RegistersSnapshot& r) {
  J o = J::object();
  o.set("valid", J::boolean(r.valid));
  o.set("thread", J::integer(r.thread));
  J a = J::array();
  for (const auto& rv : r.regs) {
    J e = J::object();
    e.set("name", J::string(rv.name));
    e.set("value", J::string(hx(rv.value)));
    e.set("bits", J::integer(rv.bits));
    if (rv.isFlags) e.set("flags", J::boolean(true));
    a.push(std::move(e));
  }
  o.set("registers", std::move(a));
  return o;
}
J jDisasm(const DisasmResult& d) {
  J o = J::object();
  if (d.hasPc) o.set("pc", J::string(hx(d.pc)));
  if (!d.image.empty()) o.set("image", J::string(d.image));
  J lines = J::array();
  for (const auto& ln : d.lines) {
    J e = J::object();
    e.set("addr", J::string(hx(ln.addr)));
    e.set("size", J::integer(ln.size));
    e.set("mnemonic", J::string(ln.mnemonic));
    e.set("op", J::string(ln.opStr));
    e.set("kind", J::string(insnKindStr(ln.kind)));
    if (ln.isPc) e.set("isPc", J::boolean(true));
    if (ln.hasFunc) { if (ln.funcHeader) e.set("func", J::string(*ln.funcHeader)); e.set("funcOffset", J::integer((long long)ln.funcOffset)); }
    if (ln.source) e.set("source", jSource(*ln.source));
    if (ln.target) { J t = J::object(); t.set("addr", J::string(hx(ln.target->addr))); if (!ln.target->symbol.empty()) t.set("symbol", J::string(ln.target->symbol)); if (ln.target->indirect) t.set("indirect", J::boolean(true)); if (!ln.target->resolved) t.set("resolved", J::boolean(false)); e.set("target", std::move(t)); }
    if (ln.syscall) e.set("syscall", jSyscall(*ln.syscall));
    if (!ln.callAnnotation.empty()) e.set("callAnnotation", J::string(ln.callAnnotation));
    if (!ln.memo.empty()) e.set("memo", J::string(ln.memo));
    if (ln.bp.kind != BpMark::None) { J b = J::object(); b.set("id", J::integer(ln.bp.id)); b.set("enabled", J::boolean(ln.bp.enabled)); e.set("bp", std::move(b)); }
    lines.push(std::move(e));
  }
  o.set("lines", std::move(lines));
  o.set("nextAddr", J::string(hx(d.nextAddr)));
  return o;
}
J jBreakpoints(const std::vector<BreakpointInfo>& bs) {
  J a = J::array();
  for (const auto& b : bs) {
    J o = J::object();
    o.set("id", J::integer(b.id));
    o.set("addr", J::string(hx(b.addr)));
    o.set("kind", J::string(bpKindStr(b.kind)));
    o.set("enabled", J::boolean(b.enabled));
    o.set("hits", J::integer((long long)b.hits));
    if (!b.symbol.empty()) o.set("symbol", J::string(b.symbol));
    if (b.kind == BpKind::Watch) { o.set("watchSize", J::integer(b.watchSize)); o.set("onRead", J::boolean(b.onRead)); o.set("onWrite", J::boolean(b.onWrite)); }
    a.push(std::move(o));
  }
  return a;
}
J jImages(const std::vector<ImageInfo>& v) {
  J a = J::array();
  for (const auto& i : v) {
    J o = J::object();
    o.set("name", J::string(i.name));
    o.set("path", J::string(i.path));
    o.set("loadAddr", J::string(hx(i.loadAddr)));
    o.set("slide", J::string(hx(i.slide)));
    o.set("textSize", J::string(hx(i.textSize)));
    if (!i.uuid.empty()) o.set("uuid", J::string(i.uuid));
    if (i.isMain) o.set("main", J::boolean(true));
    a.push(std::move(o));
  }
  return a;
}
J jSegments(const SegmentList& s) {
  J o = J::object();
  o.set("found", J::boolean(s.found));
  o.set("image", J::string(s.image));
  o.set("slide", J::string(hx(s.slide)));
  J a = J::array();
  for (const auto& g : s.segments) {
    J e = J::object();
    e.set("name", J::string(g.name));
    e.set("vmaddr", J::string(hx(g.vmaddr)));
    e.set("vmsize", J::string(hx(g.vmsize)));
    e.set("runtime", J::string(hx(g.vmaddr + s.slide)));
    a.push(std::move(e));
  }
  o.set("segments", std::move(a));
  return o;
}
J jMemory(const MemoryBlock& m) {
  J o = J::object();
  o.set("ok", J::boolean(m.ok));
  o.set("addr", J::string(hx(m.addr)));
  if (m.ok) {
    static const char* H = "0123456789abcdef";
    std::string hex; hex.reserve(m.bytes.size() * 2);
    for (uint8_t b : m.bytes) { hex += H[b >> 4]; hex += H[b & 0xf]; }
    o.set("hex", J::string(hex));
    o.set("length", J::integer((long long)m.bytes.size()));
  }
  return o;
}
J jState(McpEngine& eng) {
  J o = J::object();
  RunState st = eng.dbg().state();
  o.set("state", J::string(st == RunState::Idle ? "idle" : st == RunState::Running ? "running" : "stopped"));
  o.set("attached", J::boolean(eng.dbg().attached()));
  o.set("pid", J::integer((long long)eng.dbg().pid()));
  ArchInfo ai = eng.dbg().arch();
  if (ai.valid) o.set("arch", J::string(ai.name));
  return o;
}

J jThreads(const std::vector<ThreadInfo>& ts) {
  J a = J::array();
  for (const auto& t : ts) { J o = J::object(); o.set("id", J::integer(t.id)); if (t.isStopThread) o.set("stopThread", J::boolean(true)); a.push(std::move(o)); }
  return a;
}
J jSymbolsPage(const SymbolPage& p) {
  J o = J::object();
  o.set("found", J::boolean(p.found));
  o.set("image", J::string(p.image));
  o.set("total", J::integer((long long)p.total));
  if (p.truncated) o.set("truncated", J::boolean(true));
  J a = J::array();
  for (const auto& e : p.entries) { J x = J::object(); x.set("addr", J::string(hx(e.addr))); x.set("name", J::string(e.name)); a.push(std::move(x)); }
  o.set("entries", std::move(a));
  return o;
}
J jAnnotations(const AnnotationList& al) {
  J o = J::object();
  o.set("found", J::boolean(al.found));
  o.set("image", J::string(al.image));
  o.set("slide", J::string(hx(al.slide)));
  if (!al.path.empty()) o.set("path", J::string(al.path));
  J a = J::array();
  for (const auto& n : al.annots) {
    J x = J::object();
    x.set("unslid", J::string(hx(n.unslid)));
    x.set("runtime", J::string(hx(n.unslid + al.slide)));
    if (!n.name.empty()) x.set("name", J::string(n.name));
    if (!n.memo.empty()) x.set("memo", J::string(n.memo));
    a.push(std::move(x));
  }
  o.set("annotations", std::move(a));
  return o;
}
J jSyscallStatus(const SyscallWatchStatus& s) {
  J o = J::object();
  o.set("active", J::boolean(s.active));
  o.set("stopMode", J::boolean(s.stopMode));
  o.set("traceMode", J::boolean(s.traceMode));
  o.set("filter", J::string(s.filter.empty() ? "all" : s.filter));
  o.set("total", J::integer((long long)s.total));
  J counts = J::array();
  for (const auto& c : s.counts) { J x = J::object(); x.set("name", J::string(c.first)); x.set("count", J::integer((long long)c.second)); counts.push(std::move(x)); }
  o.set("counts", std::move(counts));
  if (!s.trace.empty()) { J tr = J::array(); for (const auto& t : s.trace) tr.push(J::string(t)); o.set("trace", std::move(tr)); }
  return o;
}
J jSyscallNames(const SyscallNameList& n) {
  J o = J::object();
  J bsd = J::array(); for (const auto& s : n.bsd) bsd.push(J::string(s)); o.set("bsd", std::move(bsd));
  J mach = J::array(); for (const auto& s : n.mach) mach.push(J::string(s)); o.set("mach", std::move(mach));
  return o;
}
J jVectors(const VectorRegisters& v) {
  J o = J::object();
  o.set("fetched", J::boolean(v.fetched));
  J a = J::array();
  static const char* H = "0123456789abcdef";
  for (const auto& r : v.regs) {
    J x = J::object(); x.set("name", J::string(r.name));
    std::string hexs = "0x";
    for (auto it = r.bytes.rbegin(); it != r.bytes.rend(); ++it) { hexs += H[*it >> 4]; hexs += H[*it & 0xf]; } // 上位→下位
    x.set("value", J::string(hexs));
    a.push(std::move(x));
  }
  o.set("registers", std::move(a));
  return o;
}
J jDebugRegs(const DebugRegisters& d) {
  J o = J::object();
  o.set("fetched", J::boolean(d.fetched));
  J a = J::array();
  for (const auto& r : d.regs) { J x = J::object(); x.set("name", J::string(r.name)); x.set("value", J::string(hx(r.value))); a.push(std::move(x)); }
  o.set("registers", std::move(a));
  return o;
}

// 実行系の停止結果を 1 つの JSON に。
J jResume(McpEngine& eng, McpEngine::Outcome oc) {
  if (oc == McpEngine::Outcome::Exited) { J o = J::object(); o.set("outcome", J::string("exited")); return o; }
  J o = jStop(eng, eng.lastStop(), true);
  o.set("outcome", J::string(oc == McpEngine::Outcome::TimedOut ? "timed_out" : "stopped"));
  if (oc == McpEngine::Outcome::TimedOut) o.set("timedOut", J::boolean(true));
  return o;
}

// ========================= JSON-RPC over stdio =========================

const char* kProtocolVersion = "2024-11-05";
const char* kServerName = "ta2debug";
const char* kServerVersion = "0.2-mcp";

bool readLine(std::string& out) {
  out.clear();
  int c;
  while ((c = fgetc(stdin)) != EOF) {
    if (c == '\n') { if (!out.empty() && out.back() == '\r') out.pop_back(); return true; }
    out.push_back((char)c);
  }
  return !out.empty();
}
void sendMessage(const J& msg) {
  std::string s = msg.dump();
  fwrite(s.data(), 1, s.size(), stdout); fputc('\n', stdout); fflush(stdout);
}
J makeResponse(const J& id) { J r = J::object(); r.set("jsonrpc", J::string("2.0")); r.set("id", id); return r; }
void sendResult(const J& id, J result) { J r = makeResponse(id); r.set("result", std::move(result)); sendMessage(r); }
void sendError(const J& id, int code, const std::string& message) {
  J r = makeResponse(id);
  J e = J::object(); e.set("code", J::integer(code)); e.set("message", J::string(message));
  r.set("error", std::move(e)); sendMessage(r);
}

// tool 結果（content:[{type:"text", text:...}]）。
J toolText(const std::string& text, bool isError = false) {
  J result = J::object();
  J arr = J::array();
  J item = J::object(); item.set("type", J::string("text")); item.set("text", J::string(text));
  arr.push(std::move(item));
  result.set("content", std::move(arr));
  if (isError) result.set("isError", J::boolean(true));
  return result;
}
J toolJson(const J& obj) { return toolText(obj.dump()); }     // 構造化 JSON をテキストブロックで返す
J toolErr(const std::string& msg) { return toolText(msg, true); }

std::string joinLines(const std::vector<std::string>& lines) {
  std::string s; for (size_t i = 0; i < lines.size(); i++) { if (i) s += '\n'; s += lines[i]; } return s;
}

// ---- 引数アクセス ----
std::string aStr(const J* a, const char* k, const std::string& def = "") { if (!a) return def; const J* v = a->get(k); return (v && v->isString()) ? v->asString() : def; }
bool aHas(const J* a, const char* k) { return a && a->has(k); }
long long aInt(const J* a, const char* k, long long def) { if (!a) return def; const J* v = a->get(k); return (v && v->isNumber()) ? v->asInt() : def; }
bool aBool(const J* a, const char* k, bool def) { if (!a) return def; const J* v = a->get(k); return (v && v->isBool()) ? v->asBool() : def; }
double aNum(const J* a, const char* k, double def) { if (!a) return def; const J* v = a->get(k); return (v && v->isNumber()) ? v->asNumber() : def; }
// 値引数: 文字列（式）でも数値でも受け、式文字列として返す（式パーサは 10 進/16 進/シンボルを解釈）。
std::string aValue(const J* a, const char* k) {
  if (!a) return "";
  const J* v = a->get(k);
  if (!v) return "";
  if (v->isString()) return v->asString();
  if (v->isNumber()) return std::to_string((long long)v->asInt());
  return "";
}

const double kDefaultTimeout = 30.0; // 実行系ツールの既定タイムアウト（秒）。0 で無期限。

// 変更系コマンドの共通結果（ok + 値 + メッセージ）。
J okResult(McpEngine& eng, const McpEngine::Exec& e) {
  J o = J::object(); o.set("ok", J::boolean(true));
  if (e.result.value) o.set("value", J::string(hx(*e.result.value)));
  std::string m = eng.tr().tr(e.result.message); if (!m.empty()) o.set("message", J::string(m));
  return o;
}

// ========================= tools/list =========================

// 入力スキーマを組む小ヘルパ。
struct Prop { const char* name; const char* type; const char* desc; bool required; };
J schemaOf(std::initializer_list<Prop> props) {
  J schema = J::object();
  schema.set("type", J::string("object"));
  J p = J::object();
  J req = J::array();
  for (const auto& pr : props) {
    J one = J::object(); one.set("type", J::string(pr.type)); one.set("description", J::string(pr.desc));
    p.set(pr.name, std::move(one));
    if (pr.required) req.push(J::string(pr.name));
  }
  schema.set("properties", std::move(p));
  if (req.items().size()) schema.set("required", std::move(req));
  return schema;
}
void addTool(J& tools, const char* name, const char* desc, J schema) {
  J t = J::object();
  t.set("name", J::string(name));
  t.set("description", J::string(desc));
  t.set("inputSchema", std::move(schema));
  tools.push(std::move(t));
}

J toolsList() {
  J tools = J::array();
  const char* TO = "Max seconds to wait for a stop; 0 = no limit. Default 30. On timeout the target is force-stopped and the result has outcome=timed_out with the location (unintended-infinite-loop guard).";

  // 実行系
  addTool(tools, "launch",
    "Launch a self-built program under the debugger and stop at its entry. Returns the stop (StopInfo JSON). SELF-BUILT PROGRAMS ONLY.",
    schemaOf({{"program","string","Path to the executable.",true},{"args","array","Optional command-line arguments (strings).",false},{"timeout_sec","number",TO,false}}));
  addTool(tools, "attach", "Attach to a running process by pid. The target keeps running; set breakpoints then call wait/cont. SELF-BUILT PROGRAMS ONLY.",
    schemaOf({{"pid","integer","Process id to attach to.",true}}));
  addTool(tools, "detach", "Detach from the target.", schemaOf({}));
  addTool(tools, "restart", "Re-launch the previously launched target at the same addresses (breakpoints restored). Returns the entry stop.",
    schemaOf({{"timeout_sec","number",TO,false}}));
  addTool(tools, "cont", "Continue execution until the next stop (breakpoint/exception) or exit. Returns the stop.",
    schemaOf({{"timeout_sec","number",TO,false}}));
  addTool(tools, "step_into", "Execute one instruction (step into calls). Returns the stop.", schemaOf({{"timeout_sec","number",TO,false}}));
  addTool(tools, "step_over", "Step over one instruction (do not descend into calls). Returns the stop.", schemaOf({{"timeout_sec","number",TO,false}}));
  addTool(tools, "auto", "Auto-continue to the next interesting instruction. Returns the stop.",
    schemaOf({{"kinds","string","Space-separated of call|syscall|sc|ret|all. Default all.",false},{"timeout_sec","number",TO,false}}));
  addTool(tools, "interrupt", "Force-stop a running target (like Ctrl+C). Returns the stop.", schemaOf({{"timeout_sec","number",TO,false}}));
  addTool(tools, "wait", "Wait for the target (left running, e.g. after attach) to stop or exit. Returns the stop.", schemaOf({{"timeout_sec","number",TO,false}}));

  // 検査
  addTool(tools, "state", "Current run state: idle/running/stopped, attached, pid, arch.", schemaOf({}));
  addTool(tools, "stop_info", "The most recent stop as StopInfo JSON (with backtrace).", schemaOf({}));
  addTool(tools, "registers", "General-purpose registers at the stop.", schemaOf({{"thread","integer","Thread id (0 = stop thread).",false}}));
  addTool(tools, "backtrace", "Call stack (CFI-accurate) as frames.", schemaOf({{"thread","integer","Thread id (0 = stop thread).",false}}));
  addTool(tools, "disassemble", "Disassemble count instructions. addr is an expression (symbol/hex/reg); omit for current PC.",
    schemaOf({{"addr","string","Start address expression (e.g. 'main', '0x1000', '$pc'). Omit = PC.",false},{"count","integer","Instruction count (default 16).",false}}));
  addTool(tools, "read_memory", "Read length bytes at an address expression; returns hex.",
    schemaOf({{"addr","string","Address expression.",true},{"length","integer","Byte count (default 64).",false}}));
  addTool(tools, "scan_nonzero", "Scan a memory range for any non-zero byte. Give 'start' plus either 'end' (end address, exclusive) or 'size' (byte count). 'value' in the result is the first non-zero byte's address (0x0 if the range is all zero); 'message' states the finding.",
    schemaOf({{"start","string","Start address expression.",true},{"end","string","End address expression (exclusive). Give this OR size.",false},{"size","string","Byte count expression. Give this OR end.",false}}));
  addTool(tools, "symbol", "Resolve an address expression to image/symbol/offset (+source if available).",
    schemaOf({{"addr","string","Address expression.",true}}));
  addTool(tools, "eval", "Evaluate an expression to a 64-bit value (hex + decimal).",
    schemaOf({{"expr","string","Expression (symbols, registers with $, hex, arithmetic).",true}}));
  addTool(tools, "breakpoints", "List all breakpoints/watchpoints. Returns {breakpoints:[...], reserved:[...]} where 'reserved' are name/expression breakpoints waiting for an unloaded library (pid = reservation number).", schemaOf({}));
  addTool(tools, "images", "List loaded images (main executable + libraries) with load addresses and slides.", schemaOf({}));
  addTool(tools, "segments", "List an image's segments (runtime addresses).", schemaOf({{"image","string","Image name; omit = main executable.",false}}));

  // ブレイク
  addTool(tools, "set_breakpoint", "Set a breakpoint at an address expression (symbol or address). Returns the created breakpoint. If the name/library is not loaded yet (e.g. a dlopen'd library symbol or an 'm'-registered annotation name), it is RESERVED and auto-applied once that image loads (result has reserved:true, pid); cancel with delete_breakpoint ref='P<pid>'.",
    schemaOf({{"at","string","Address expression or symbol (e.g. 'main', '0x100003f60', 'libfoo.dylib!bar').",true},{"hw","boolean","Use a hardware execution breakpoint (debug register).",false}}));
  addTool(tools, "set_watchpoint", "Set a data watchpoint at an address expression.",
    schemaOf({{"at","string","Address expression.",true},{"size","integer","1/2/4/8 bytes (default 8).",false},{"on_read","boolean","Trap on read.",false},{"on_write","boolean","Trap on write (default true).",false}}));
  addTool(tools, "toggle_breakpoint", "Enable/disable a breakpoint by id (or address expression).", schemaOf({{"ref","string","#id or address expression.",true}}));
  addTool(tools, "delete_breakpoint", "Delete a breakpoint by id (or address expression), or cancel a pending reservation with 'P<pid>'.", schemaOf({{"ref","string","#id, address expression, or 'P<pid>' for a reservation.",true}}));

  // メモリ書き込み
  addTool(tools, "write_memory", "Write raw bytes (hex) at an address expression.",
    schemaOf({{"addr","string","Address expression.",true},{"hex","string","Bytes as hex, e.g. '90 90' or '9090'.",true}}));
  addTool(tools, "write_value", "Write an integer value of the given size (1/2/4/8 bytes) at an address.",
    schemaOf({{"addr","string","Address expression.",true},{"value","string","Value (number or expression).",true},{"size","integer","Byte width 1/2/4/8 (default 8).",false}}));
  addTool(tools, "memset", "Fill size bytes at an address with a byte value.",
    schemaOf({{"addr","string","Address expression.",true},{"value","string","Byte value (number or expression).",true},{"size","string","Byte count (number or expression).",true}}));
  addTool(tools, "dump_memory_to_file", "Write size bytes from the target's memory to a local file.",
    schemaOf({{"addr","string","Address expression.",true},{"size","string","Byte count.",true},{"path","string","Output file path.",true}}));
  addTool(tools, "load_file_to_memory", "Load a local file's bytes into the target's memory.",
    schemaOf({{"addr","string","Destination address expression.",true},{"size","string","Byte count.",true},{"path","string","Input file path.",true}}));

  // 注釈（自作プログラムのシンボル名/メモを UUID 別ファイルに永続化）
  addTool(tools, "annotate", "Name an address (persisted per-image). Shows up in disasm/backtrace and is usable as a symbol.",
    schemaOf({{"addr","string","Address expression.",true},{"name","string","Symbol name to assign.",true},{"memo","string","Optional free-text memo.",false}}));
  addTool(tools, "set_memo", "Attach a free-text memo to an address.", schemaOf({{"addr","string","Address expression.",true},{"memo","string","Memo text.",true}}));
  addTool(tools, "remove_annotation", "Remove the annotation at an address.", schemaOf({{"addr","string","Address expression.",true}}));
  addTool(tools, "annotations", "List annotations of an image.", schemaOf({{"image","string","Image name; omit = main executable.",false}}));

  // syscall / Mach-trap トレース
  addTool(tools, "syscall_watch", "Start counting/tracing syscalls via dtrace (non-stopping). filter: a name, 'all', 'mach', 'mach:<name>', or 'off'. "
    "Counts accumulate only while the session is live; read them with syscall_status while the target is STOPPED (they are cleared when the target exits/detaches).",
    schemaOf({{"filter","string","Filter spec (default 'all').",false}}));
  addTool(tools, "syscall_stop", "Stop the target at matching syscalls (dtrace catchpoint). Same filter spec as syscall_watch. "
    "Note: dtrace instrumentation has a brief arming latency after cont, so a syscall that fires in the first few tens of ms (e.g. the only call of an ultra-short-lived program) may be missed; longer-lived targets catch reliably.",
    schemaOf({{"filter","string","Filter spec (default 'all').",false}}));
  addTool(tools, "syscall_status", "Current syscall watch/stop status, counts, and recent trace. Meaningful only while attached (counts are cleared on exit/detach).", schemaOf({}));
  addTool(tools, "syscall_names", "List valid BSD syscall and Mach-trap names (optionally substring-filtered).",
    schemaOf({{"filter","string","Substring filter (optional).",false}}));

  // その他の検査
  addTool(tools, "threads", "List target threads (id, which is the stop thread).", schemaOf({}));
  addTool(tools, "symbols", "Search symbols of an image by name substring.",
    schemaOf({{"image","string","Image name; omit = default library.",false},{"filter","string","Name substring (optional).",false},{"limit","integer","Max entries (default 100; 0 = all).",false}}));
  addTool(tools, "source_line", "Resolve an address expression to a source file:line (needs dSYM).", schemaOf({{"addr","string","Address expression.",true}}));
  addTool(tools, "read_string", "Read a NUL-terminated C string at an address expression.",
    schemaOf({{"addr","string","Address expression.",true},{"max","integer","Max bytes to scan (default 256).",false}}));
  addTool(tools, "vector_registers", "Vector/FP registers (xmm/v) at the stop.", schemaOf({{"thread","integer","Thread id (0 = stop thread).",false}}));
  addTool(tools, "debug_registers", "Raw debug registers (dr/bvr...) at the stop.", schemaOf({{"thread","integer","Thread id (0 = stop thread).",false}}));
  addTool(tools, "set_syntax", "Set disassembly syntax to 'intel' or 'att' (x86 only).", schemaOf({{"syntax","string","'intel' or 'att'.",true}}));
  addTool(tools, "set_autocmd", "Enable/disable auto-applying commands/<UUID>.ta2cmd when a dylib loads (default on). Returns ok + state.", schemaOf({{"enabled","boolean","true=enable, false=disable.",true}}));
  addTool(tools, "restore_text", "Restore an image's __TEXT segment from the on-disk executable file (undoes self-modification/patches). image empty = main executable.", schemaOf({{"image","string","Image name (empty = main executable).",false}}));
  addTool(tools, "call", "Call a function in the target and return its value (rax/x0). Integer/pointer args and return only; stopped only. Other threads are frozen during the call; Ctrl+C-equivalent interrupt rolls back. expr like 'foo(1, 0x2a)'.", schemaOf({{"expr","string","Call expression: func(arg, ...). func and args are address/integer expressions.",true}}));

  // 汎用
  addTool(tools, "exec", "Escape hatch: run one raw ta2debug command line and return its plain text. Use list_commands to discover commands.",
    schemaOf({{"command","string","A single ta2debug command line.",true}}));
  addTool(tools, "list_commands", "Machine-readable catalog of all ta2debug commands (JSON).", schemaOf({}));

  J result = J::object();
  result.set("tools", std::move(tools));
  return result;
}

// ========================= tools/call ディスパッチ =========================

// 実行系の共通処理（cmdline を timeout 付きで走らせて停止 JSON を返す）。
J runResumeTool(McpEngine& eng, const std::string& cmdline, double timeoutSec) {
  std::string err;
  McpEngine::Outcome oc = eng.runResuming(cmdline, timeoutSec, err);
  if (oc == McpEngine::Outcome::Error) return toolErr(err.empty() ? "command failed" : err);
  return toolJson(jResume(eng, oc));
}

// at(式) を "b"/"bh" で張り、作成されたブレイクを返す。
J setBreakpointTool(McpEngine& eng, const J* args) {
  std::string at = aStr(args, "at");
  if (at.empty()) return toolErr("set_breakpoint requires 'at'");
  bool hw = aBool(args, "hw", false);
  McpEngine::Exec e = eng.execCmd((hw ? "bh " : "b ") + at);
  if (!e.ok) return toolErr(e.error.empty() ? "failed to set breakpoint" : e.error);
  J o = J::object();
  o.set("ok", J::boolean(true));
  if (e.result.reservedPid) { // 未ロード: 名前で予約（dlopen 時に自動装着）
    o.set("reserved", J::boolean(true));
    o.set("pid", J::integer(*e.result.reservedPid));
    o.set("expr", J::string(at));
  }
  if (e.result.breakpointId) {
    int id = *e.result.breakpointId;
    o.set("id", J::integer(id));
    for (const auto& b : eng.dbg().breakpoints()) if (b.id == id) { J bp = J::object();
      bp.set("id", J::integer(b.id)); bp.set("addr", J::string(hx(b.addr))); bp.set("kind", J::string(bpKindStr(b.kind)));
      bp.set("enabled", J::boolean(b.enabled)); if (!b.symbol.empty()) bp.set("symbol", J::string(b.symbol));
      o.set("breakpoint", std::move(bp)); break; }
  }
  std::string msg = eng.tr().tr(e.result.message); if (!msg.empty()) o.set("message", J::string(msg));
  return toolJson(o);
}

J setWatchpointTool(McpEngine& eng, const J* args) {
  std::string at = aStr(args, "at");
  if (at.empty()) return toolErr("set_watchpoint requires 'at'");
  long long size = aInt(args, "size", 8);
  bool onRead = aBool(args, "on_read", false);
  bool onWrite = aBool(args, "on_write", true);
  std::string mode = onRead && onWrite ? "rw" : onRead ? "r" : "w";
  McpEngine::Exec e = eng.execCmd("w " + at + " " + std::to_string(size) + " " + mode);
  if (!e.ok) return toolErr(e.error.empty() ? "failed to set watchpoint" : e.error);
  J o = J::object(); o.set("ok", J::boolean(true));
  if (e.result.reservedPid) { // 未ロード: 名前で予約（dlopen 時に自動装着）
    o.set("reserved", J::boolean(true));
    o.set("pid", J::integer(*e.result.reservedPid));
    o.set("expr", J::string(at));
  }
  if (e.result.breakpointId) o.set("id", J::integer(*e.result.breakpointId));
  std::string msg = eng.tr().tr(e.result.message); if (!msg.empty()) o.set("message", J::string(msg));
  return toolJson(o);
}

// 名前で予約した未解決ブレイク（未ロード待ち）の配列。
J jReserved(const std::vector<PendingNameInfo>& rs) {
  J a = J::array();
  for (const auto& p : rs) {
    J o = J::object();
    o.set("pid", J::integer(p.pid));
    o.set("expr", J::string(p.expr));
    o.set("kind", J::string(bpKindStr(p.kind)));
    a.push(std::move(o));
  }
  return a;
}

bool handleToolCall(McpEngine& eng, const J& params, J& out) {
  std::string name = params.getStr("name");
  const J* args = params.get("arguments");
  double to = aNum(args, "timeout_sec", kDefaultTimeout);

  // ---- 実行系 ----
  if (name == "launch") {
    std::string prog = aStr(args, "program");
    if (prog.empty()) { out = toolErr("launch requires 'program'"); return true; }
    std::string cmd = "run " + prog;
    if (const J* av = args ? args->get("args") : nullptr) if (av->isArray())
      for (const auto& it : av->items()) if (it.isString()) cmd += " " + it.asString();
    out = runResumeTool(eng, cmd, to); return true;
  }
  if (name == "attach") {
    if (!aHas(args, "pid")) { out = toolErr("attach requires 'pid'"); return true; }
    McpEngine::Exec e = eng.execCmd("attach " + std::to_string(aInt(args, "pid", 0)));
    if (!e.ok) { out = toolErr(e.error.empty() ? "attach failed" : e.error); return true; }
    out = toolJson(jState(eng)); return true;
  }
  if (name == "detach")  { McpEngine::Exec e = eng.execCmd("detach"); (void)e; out = toolJson(jState(eng)); return true; }
  if (name == "restart") { out = runResumeTool(eng, "restart", to); return true; }
  if (name == "cont")    { out = runResumeTool(eng, "c", to); return true; }
  if (name == "step_into") { out = runResumeTool(eng, "s", to); return true; }
  if (name == "step_over") { out = runResumeTool(eng, "n", to); return true; }
  if (name == "auto") {
    std::string kinds = aStr(args, "kinds");
    out = runResumeTool(eng, kinds.empty() ? "auto" : ("auto " + kinds), to); return true;
  }
  if (name == "wait") { out = runResumeTool(eng, "wait", to); return true; }
  if (name == "interrupt") {
    if (eng.dbg().state() != RunState::Running) { out = toolJson(jStop(eng, eng.dbg().stopInfo(), true)); return true; }
    McpEngine::Outcome oc = eng.interruptAndWait(to);
    out = toolJson(jResume(eng, oc)); return true;
  }

  // ---- 検査 ----
  if (name == "state")      { out = toolJson(jState(eng)); return true; }
  if (name == "stop_info")  { out = toolJson(jStop(eng, eng.dbg().stopInfo(), true)); return true; }
  if (name == "registers")  { out = toolJson(jRegisters(eng.dbg().registers((ThreadId)aInt(args, "thread", 0)))); return true; }
  if (name == "backtrace")  { out = toolJson(jBacktrace(eng, eng.dbg().backtrace((ThreadId)aInt(args, "thread", 0)))); return true; }
  if (name == "breakpoints"){ J o = J::object(); o.set("breakpoints", jBreakpoints(eng.dbg().breakpoints()));
    o.set("reserved", jReserved(eng.dbg().pendingBreakpoints().names)); out = toolJson(o); return true; }
  if (name == "images")     { out = toolJson(jImages(eng.dbg().images())); return true; }
  if (name == "segments")   { out = toolJson(jSegments(eng.dbg().segments(aStr(args, "image")))); return true; }
  if (name == "disassemble") {
    uint64_t addr = 0;
    if (aHas(args, "addr") && !aStr(args, "addr").empty()) {
      std::string err; if (!eng.evalExpr(aStr(args, "addr"), addr, err)) { out = toolErr(err); return true; }
    }
    int count = (int)aInt(args, "count", 16); if (count <= 0) count = 16;
    out = toolJson(jDisasm(eng.dbg().disassemble(addr, count))); return true;
  }
  if (name == "read_memory") {
    std::string err; uint64_t addr = 0;
    if (!eng.evalExpr(aStr(args, "addr"), addr, err)) { out = toolErr(err); return true; }
    long long len = aInt(args, "length", 64); if (len <= 0) len = 64;
    out = toolJson(jMemory(eng.dbg().readMemory(addr, (size_t)len))); return true;
  }
  if (name == "scan_nonzero") {
    std::string start = aStr(args, "start"), end = aStr(args, "end"), size = aStr(args, "size");
    if (start.empty()) { out = toolErr("scan_nonzero requires 'start'"); return true; }
    std::string cmd;
    if (!size.empty())      cmd = "nz " + start + ",+" + size;   // 開始＋サイズ
    else if (!end.empty())  cmd = "nz " + start + "," + end;     // 開始＋終了アドレス
    else { out = toolErr("scan_nonzero requires 'end' or 'size'"); return true; }
    McpEngine::Exec e = eng.execCmd(cmd);
    out = e.ok ? toolJson(okResult(eng, e)) : toolErr(e.error.empty() ? "scan failed" : e.error); return true;
  }
  if (name == "symbol") {
    std::string err; uint64_t addr = 0;
    if (!eng.evalExpr(aStr(args, "addr"), addr, err)) { out = toolErr(err); return true; }
    out = toolJson(jSym(eng.dbg().describe(addr))); return true;
  }
  if (name == "eval") {
    std::string err; uint64_t v = 0;
    if (!eng.evalExpr(aStr(args, "expr"), v, err)) { out = toolErr(err); return true; }
    J o = J::object(); o.set("hex", J::string(hx(v))); o.set("value", J::integer((long long)v)); o.set("u64", J::string(std::to_string((unsigned long long)v)));
    out = toolJson(o); return true;
  }

  // ---- ブレイク ----
  if (name == "set_breakpoint") { out = setBreakpointTool(eng, args); return true; }
  if (name == "set_watchpoint") { out = setWatchpointTool(eng, args); return true; }
  if (name == "toggle_breakpoint" || name == "delete_breakpoint") {
    std::string ref = aStr(args, "ref");
    if (ref.empty()) { out = toolErr(name + " requires 'ref'"); return true; }
    McpEngine::Exec e = eng.execCmd((name == "toggle_breakpoint" ? "bt " : "bd ") + ref);
    if (!e.ok) { out = toolErr(e.error.empty() ? "failed" : e.error); return true; }
    J o = J::object(); o.set("ok", J::boolean(true)); o.set("breakpoints", jBreakpoints(eng.dbg().breakpoints()));
    o.set("reserved", jReserved(eng.dbg().pendingBreakpoints().names));
    out = toolJson(o); return true;
  }

  // ---- メモリ書き込み ----
  if (name == "write_memory") {
    std::string addr = aStr(args, "addr"), hexb = aStr(args, "hex");
    if (addr.empty() || hexb.empty()) { out = toolErr("write_memory requires 'addr' and 'hex'"); return true; }
    McpEngine::Exec e = eng.execCmd("setmem " + addr + "," + hexb);
    out = e.ok ? toolJson(okResult(eng, e)) : toolErr(e.error.empty() ? "write failed" : e.error); return true;
  }
  if (name == "write_value") {
    std::string addr = aStr(args, "addr"), val = aValue(args, "value");
    if (addr.empty() || val.empty()) { out = toolErr("write_value requires 'addr' and 'value'"); return true; }
    long long size = aInt(args, "size", 8);
    const char* cmd = size == 1 ? "setmem1" : size == 2 ? "setmem2" : size == 4 ? "setmem4" : "setmem8";
    McpEngine::Exec e = eng.execCmd(std::string(cmd) + " " + addr + "," + val);
    out = e.ok ? toolJson(okResult(eng, e)) : toolErr(e.error.empty() ? "write failed" : e.error); return true;
  }
  if (name == "memset") {
    std::string addr = aStr(args, "addr"), val = aValue(args, "value"), size = aValue(args, "size");
    if (addr.empty() || val.empty() || size.empty()) { out = toolErr("memset requires 'addr','value','size'"); return true; }
    McpEngine::Exec e = eng.execCmd("memset " + addr + "," + val + "," + size);
    out = e.ok ? toolJson(okResult(eng, e)) : toolErr(e.error.empty() ? "memset failed" : e.error); return true;
  }
  if (name == "dump_memory_to_file" || name == "load_file_to_memory") {
    std::string addr = aStr(args, "addr"), size = aValue(args, "size"), path = aStr(args, "path");
    if (addr.empty() || size.empty() || path.empty()) { out = toolErr(name + " requires 'addr','size','path'"); return true; }
    McpEngine::Exec e = eng.execCmd((name == "dump_memory_to_file" ? "wf " : "rf ") + addr + "," + size + "," + path);
    out = e.ok ? toolJson(okResult(eng, e)) : toolErr(e.error.empty() ? "failed" : e.error); return true;
  }

  // ---- 注釈 ----
  if (name == "annotate") {
    std::string addr = aStr(args, "addr"), nm = aStr(args, "name");
    if (addr.empty() || nm.empty()) { out = toolErr("annotate requires 'addr' and 'name'"); return true; }
    std::string cmd = "ann " + addr + "," + nm; if (aHas(args, "memo")) cmd += "," + aStr(args, "memo");
    McpEngine::Exec e = eng.execCmd(cmd);
    out = e.ok ? toolJson(okResult(eng, e)) : toolErr(e.error.empty() ? "annotate failed" : e.error); return true;
  }
  if (name == "set_memo") {
    std::string addr = aStr(args, "addr");
    if (addr.empty()) { out = toolErr("set_memo requires 'addr'"); return true; }
    McpEngine::Exec e = eng.execCmd("memo " + addr + "," + aStr(args, "memo"));
    out = e.ok ? toolJson(okResult(eng, e)) : toolErr(e.error.empty() ? "memo failed" : e.error); return true;
  }
  if (name == "remove_annotation") {
    std::string addr = aStr(args, "addr");
    if (addr.empty()) { out = toolErr("remove_annotation requires 'addr'"); return true; }
    McpEngine::Exec e = eng.execCmd("unann " + addr);
    out = e.ok ? toolJson(okResult(eng, e)) : toolErr(e.error.empty() ? "unann failed" : e.error); return true;
  }
  if (name == "annotations") { out = toolJson(jAnnotations(eng.dbg().annotations(aStr(args, "image")))); return true; }

  // ---- syscall トレース ----
  if (name == "syscall_watch" || name == "syscall_stop") {
    std::string f = aStr(args, "filter"); if (f.empty()) f = "all";
    McpEngine::Exec e = eng.execCmd((name == "syscall_watch" ? "scwatch " : "scstop ") + f);
    if (!e.ok) { out = toolErr(e.error.empty() ? "failed" : e.error); return true; }
    out = toolJson(jSyscallStatus(eng.dbg().syscallWatch())); return true;
  }
  if (name == "syscall_status") { out = toolJson(jSyscallStatus(eng.dbg().syscallWatch())); return true; }
  if (name == "syscall_names") {
    SyscallNameList ns; Msg err;
    if (!Debugger::syscallNames(aStr(args, "filter"), ns, err)) { out = toolErr(eng.tr().tr(err)); return true; }
    out = toolJson(jSyscallNames(ns)); return true;
  }

  // ---- その他の検査 ----
  if (name == "threads") { out = toolJson(jThreads(eng.dbg().threads())); return true; }
  if (name == "symbols") {
    out = toolJson(jSymbolsPage(eng.dbg().symbols(aStr(args, "image"), aStr(args, "filter"), (size_t)aInt(args, "limit", 100)))); return true;
  }
  if (name == "source_line") {
    std::string err; uint64_t a = 0;
    if (!eng.evalExpr(aStr(args, "addr"), a, err)) { out = toolErr(err); return true; }
    SourceLoc loc;
    if (eng.dbg().sourceLine(a, loc)) out = toolJson(jSource(loc));
    else { J o = J::object(); o.set("found", J::boolean(false)); out = toolJson(o); }
    return true;
  }
  if (name == "read_string") {
    std::string err; uint64_t a = 0;
    if (!eng.evalExpr(aStr(args, "addr"), a, err)) { out = toolErr(err); return true; }
    long long mx = aInt(args, "max", 256); if (mx <= 0) mx = 256;
    MemoryBlock m = eng.dbg().readMemory(a, (size_t)mx);
    J o = J::object(); o.set("addr", J::string(hx(a))); o.set("ok", J::boolean(m.ok));
    if (m.ok) {
      std::string s; bool term = false;
      for (uint8_t b : m.bytes) { if (b == 0) { term = true; break; } s += (char)b; }
      o.set("string", J::string(s));
      o.set("length", J::integer((long long)s.size()));
      o.set("nulTerminated", J::boolean(term));
    }
    out = toolJson(o); return true;
  }
  if (name == "vector_registers") { out = toolJson(jVectors(eng.dbg().vectorRegisters((ThreadId)aInt(args, "thread", 0)))); return true; }
  if (name == "debug_registers")  { out = toolJson(jDebugRegs(eng.dbg().debugRegisters((ThreadId)aInt(args, "thread", 0)))); return true; }
  if (name == "set_syntax") {
    std::string s = aStr(args, "syntax");
    if (s != "intel" && s != "att" && s != "atandt") { out = toolErr("syntax must be 'intel' or 'att'"); return true; }
    McpEngine::Exec e = eng.execCmd(s == "intel" ? "intel" : "atandt");
    out = e.ok ? toolJson(okResult(eng, e)) : toolErr(e.error.empty() ? "failed" : e.error); return true;
  }
  if (name == "set_autocmd") {
    bool on = aBool(args, "enabled", true);
    eng.dbg().setAutocmd(on);
    J o = J::object(); o.set("ok", J::boolean(true)); o.set("autocmd", J::boolean(on));
    o.set("message", J::string(eng.tr().tr(Msg::of(on ? MsgId::UiAutocmdOn : MsgId::UiAutocmdOff))));
    out = toolJson(o); return true;
  }
  if (name == "restore_text") {
    std::string img = aStr(args, "image"); // 空=主実行ファイル
    McpEngine::Exec e = eng.execCmd(img.empty() ? std::string("restoretext") : ("restoretext " + img));
    out = e.ok ? toolJson(okResult(eng, e)) : toolErr(e.error.empty() ? "failed" : e.error); return true;
  }
  if (name == "call") {
    std::string expr = aStr(args, "expr");
    if (expr.empty()) { out = toolErr("call requires 'expr'"); return true; }
    McpEngine::Exec e = eng.execCmd("call " + expr);
    out = e.ok ? toolJson(okResult(eng, e)) : toolErr(e.error.empty() ? "failed" : e.error); return true;
  }

  // ---- 汎用 ----
  if (name == "exec") {
    if (!args || !args->has("command")) { out = toolErr("exec requires 'command'"); return true; }
    out = toolText(joinLines(eng.runText(aStr(args, "command")))); return true;
  }
  if (name == "list_commands") { out = toolText(CommandInterpreter::catalogJson()); return true; }

  return false; // 不明なツール → 呼び出し側が JSON-RPC error
}

void handleRequest(const J& req, McpEngine& eng) {
  std::string method = req.getStr("method");
  const J* idp = req.get("id");
  if (!idp) return; // 通知には応答しない
  J id = *idp;

  if (method == "initialize") {
    J result = J::object();
    const J* pv = nullptr;
    if (const J* params = req.get("params")) pv = params->get("protocolVersion");
    result.set("protocolVersion", J::string((pv && pv->isString()) ? pv->asString() : std::string(kProtocolVersion)));
    J caps = J::object(); caps.set("tools", J::object()); result.set("capabilities", std::move(caps));
    J info = J::object(); info.set("name", J::string(kServerName)); info.set("version", J::string(kServerVersion)); result.set("serverInfo", std::move(info));
    sendResult(id, std::move(result));
    return;
  }
  if (method == "ping") { sendResult(id, J::object()); return; }
  if (method == "tools/list") { sendResult(id, toolsList()); return; }
  if (method == "tools/call") {
    const J* params = req.get("params");
    if (!params || !params->isObject()) { sendError(id, -32602, "invalid params"); return; }
    J result;
    if (handleToolCall(eng, *params, result)) sendResult(id, std::move(result));
    else sendError(id, -32602, "unknown tool: " + params->getStr("name"));
    return;
  }
  sendError(id, -32601, "method not found: " + method);
}

} // namespace

int main(int argc, char** argv) {
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    if (a == "--no-autocmd") continue; // 後で eng に反映（dylib ロード時 .ta2cmd 自動適用を無効化）
    if (a == "-h" || a == "--help") {
      fputs(
        "ta2mcp — ta2debug MCP(stdio JSON-RPC) サーバ（自作プログラム専用）\n"
        "MCP クライアントが subprocess として起動する。root 必須（task_for_pid）。\n"
        "ツール: launch/attach/cont/step_into/step_over/auto/interrupt/wait,\n"
        "        state/registers/backtrace/disassemble/read_memory/symbol/eval/breakpoints/images/segments,\n"
        "        set_breakpoint/set_watchpoint/toggle_breakpoint/delete_breakpoint, exec, list_commands。\n",
        stdout);
      return 0;
    }
  }
  if (geteuid() != 0) { fprintf(stderr, "root 権限で実行してください\n"); return 1; }

  McpEngine eng;
  for (int i = 1; i < argc; i++) if (std::string(argv[i]) == "--no-autocmd") eng.dbg().setAutocmd(false);
  std::string line;
  while (readLine(line)) {
    bool blank = true; for (char c : line) if (c != ' ' && c != '\t') { blank = false; break; }
    if (blank) continue;
    std::string perr;
    J req = json::parse(line, perr);
    if (!perr.empty() || !req.isObject()) { sendError(J::null(), -32700, "Parse error: " + (perr.empty() ? std::string("not an object") : perr)); continue; }
    handleRequest(req, eng);
    if (eng.quitRequested()) break;
  }
  return 0;
}
