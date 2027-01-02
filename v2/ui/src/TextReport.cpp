#include "ui/TextReport.h"

#include <cstdio>
#include <cstring>

#include "core/SymbolRef.h" // formatDescribe / formatSymbolName（L1 の整形補助。v1 と同じ文字列）

namespace ta2 {
namespace ui {

using namespace engine;

namespace {
std::string hx12(uint64_t v) { char b[24]; snprintf(b, sizeof(b), "0x%012llx", (unsigned long long)v); return b; }
std::string hx(uint64_t v) { char b[24]; snprintf(b, sizeof(b), "0x%llx", (unsigned long long)v); return b; }
} // namespace

std::vector<std::string> TextReport::commandResult(const CommandResult& r) const {
  std::vector<std::string> out;
  std::string s = tr_.tr(r.message);
  // v1 が文末に "  " + describe(addr) を添えていたもの（ブレイク設定など）。
  if (r.where && r.where->hasImage) {
    std::string w = formatDescribe(*r.where);
    if (!w.empty()) s += (s.empty() ? "" : "  ") + w;
  }
  if (!s.empty()) out.push_back(s);
  return out;
}

std::string TextReport::stopReason(const StopInfo& si) const {
  // 例外は強調＋通常終了ヒント、syscall キャッチ・auto はそれぞれの Msg。notes は「  ／ 」連結。
  std::string s;
  if (!si.reason.empty()) {
    if (si.kind == StopKind::Exception)
      s = tr_.tr(Msg::of(MsgId::UiCrashHint).sub("reason", si.reason));
    else
      s = tr_.tr(si.reason);
  } else if (si.autoStop == AutoStop::Limit) {
    s = tr_.tr(Msg::of(MsgId::UiAutoLimit).num("n", si.autoSteps));
  } else if (si.autoStop == AutoStop::Interrupted) {
    s = tr_.tr(Msg::of(MsgId::UiAutoInterrupted).num("n", si.autoSteps));
  } else if (si.autoStop == AutoStop::Teardown) {
    s = tr_.tr(Msg::of(MsgId::UiAutoTeardown).num("n", si.autoSteps));
  } else if (si.autoStop != AutoStop::None) {
    const char* k = si.autoStop == AutoStop::Call ? "call" : si.autoStop == AutoStop::Syscall ? "syscall" : "ret";
    s = tr_.tr(Msg::of(MsgId::UiAutoKind).str("kind", k).num("n", si.autoSteps));
  }
  std::string sep = tr_.tr(Msg::of(MsgId::UiNoteSep));
  for (const auto& n : si.notes) {
    std::string t = tr_.tr(n);
    if (!t.empty()) s += (s.empty() ? "" : sep) + t;
  }
  return s;
}

std::string TextReport::frame(const FrameView& f) const {
  std::string line = hx12(f.pc) + " ";
  std::string w = formatDescribe(f.sym);
  if (!w.empty()) line += " " + w;
  if (!f.note.empty()) line += "  " + tr_.tr(f.note);
  return line;
}

std::vector<std::string> TextReport::backtrace(const std::vector<FrameView>& frames) const {
  std::vector<std::string> out;
  out.push_back("backtrace:");
  for (const auto& f : frames) out.push_back("  " + frame(f));
  return out;
}

std::vector<std::string> TextReport::stopReport(const StopInfo& si,
                                                const std::vector<FrameView>& frames) const {
  std::vector<std::string> out;
  std::string w = formatDescribe(si.where);
  std::string head = "stopped @ " + (w.empty() ? hx(si.pc) : w);
  if (si.bpId >= 0) { char b[48]; snprintf(b, sizeof(b), "  [bp #%d, %lluhit]", si.bpId, (unsigned long long)si.bpHits); head += b; }
  if (si.watchId >= 0) { char b[96]; snprintf(b, sizeof(b), "  [watch #%d, %lluhit @%s]", si.watchId, (unsigned long long)si.watchHits, hx(si.watchAddr).c_str()); head += b; }
  out.push_back(head);
  if (si.source) {
    std::string t = si.source->text;
    size_t a0 = t.find_first_not_of(" \t"); t = (a0 == std::string::npos) ? std::string() : t.substr(a0);
    out.push_back("src: " + si.source->file + ":" + std::to_string(si.source->line) + (t.empty() ? "" : ("  " + t)));
  }
  std::string reason = stopReason(si);
  if (!reason.empty()) out.push_back(reason);
  if (si.syscall) out.push_back("→ syscall: " + si.syscall->text());
  if (!si.callAnnotation.empty()) out.push_back("→ call: " + si.callAnnotation);
  for (const auto& l : backtrace(frames)) out.push_back(l);
  return out;
}

std::vector<std::string> TextReport::registers(const RegistersSnapshot& rs) const {
  std::vector<std::string> out;
  if (!rs.valid) { out.push_back(tr_.tr(Msg::of(MsgId::UiNotStopped))); return out; }
  out.push_back(tr_.tr(Msg::of(MsgId::UiRegsTitle)));
  for (const auto& r : rs.regs) {
    char b[80]; snprintf(b, sizeof(b), "%-7s = 0x%016llx", r.name.c_str(), (unsigned long long)r.value);
    out.push_back(b);
  }
  return out;
}

std::vector<std::string> TextReport::vectorRegisters(const VectorRegisters& vr, const std::string& want) const {
  std::vector<std::string> out;
  if (!vr.fetched) { out.push_back(tr_.tr(Msg::of(MsgId::UiVecUnavailable))); return out; }
  if (vr.regs.empty()) { out.push_back(tr_.tr(Msg::of(MsgId::UiVecArchUnsupported))); return out; }
  out.push_back(tr_.tr(Msg::of(MsgId::UiVecTitle)));
  size_t before = out.size();
  for (const auto& v : vr.regs) {
    if (!want.empty() && v.name != want) continue;
    std::string hex = "0x"; // 上位→下位で読める向き（v1 と同じ）
    for (int k = 15; k >= 0; k--) { char hb[3]; snprintf(hb, sizeof(hb), "%02x", k < (int)v.bytes.size() ? v.bytes[k] : 0); hex += hb; }
    char b[96]; snprintf(b, sizeof(b), "%-6s = %s", v.name.c_str(), hex.c_str());
    out.push_back(b);
  }
  if (out.size() == before) { out.clear(); out.push_back(tr_.tr(Msg::of(MsgId::UiVecUnknown).str("name", want))); }
  return out;
}

std::vector<std::string> TextReport::debugRegisters(const DebugRegisters& dr) const {
  std::vector<std::string> out;
  if (!dr.fetched) { out.push_back(tr_.tr(Msg::of(MsgId::UiDrUnavailable))); return out; }
  if (dr.regs.empty()) { out.push_back(tr_.tr(Msg::of(MsgId::UiDrArchUnsupported))); return out; }
  out.push_back(tr_.tr(Msg::of(MsgId::UiDrTitle)));
  for (const auto& r : dr.regs) {
    char b[80]; snprintf(b, sizeof(b), "%-9s = 0x%016llx", r.name.c_str(), (unsigned long long)r.value);
    out.push_back(b);
  }
  return out;
}

std::vector<std::string> TextReport::syscallWatch(const SyscallWatchStatus& st) const {
  std::vector<std::string> out;
  if (st.active && st.stopMode) { out.push_back(tr_.tr(Msg::of(MsgId::UiScWatchButStop))); return out; }
  if (!st.active && st.total == 0) { out.push_back(tr_.tr(Msg::of(MsgId::UiScIdle))); return out; }
  std::string filter = st.filter.empty() ? "all" : st.filter;
  MsgId head = st.traceMode ? (st.active ? MsgId::UiScTraceRunning : MsgId::UiScTraceStopped)
                            : (st.active ? MsgId::UiScWatchRunning : MsgId::UiScWatchStopped);
  out.push_back(tr_.tr(Msg::of(head).str("filter", filter).num("n", (int64_t)st.total)));
  if (st.traceMode) {
    for (const auto& line : st.trace) out.push_back(line); // 既に新しい順
  } else {
    for (const auto& c : st.counts) { char b[288]; snprintf(b, sizeof(b), "%-28s %llu", c.first.c_str(), (unsigned long long)c.second); out.push_back(b); }
  }
  if (out.size() == 1) out.push_back(tr_.tr(Msg::of(MsgId::UiScNoneYet)));
  return out;
}

std::vector<std::string> TextReport::syscallStop(const SyscallWatchStatus& st) const {
  std::vector<std::string> out;
  if (!st.stopMode || (!st.active && st.total == 0)) { out.push_back(tr_.tr(Msg::of(MsgId::UiScStopIdle))); return out; }
  std::string filter = st.filter.empty() ? "all" : st.filter;
  out.push_back(tr_.tr(Msg::of(st.active ? MsgId::UiScStopRunning : MsgId::UiScStopStopped)
                           .str("filter", filter).num("n", (int64_t)st.total)));
  for (const auto& c : st.counts) { char b[288]; snprintf(b, sizeof(b), "%-28s %llu", c.first.c_str(), (unsigned long long)c.second); out.push_back(b); }
  if (out.size() == 1) out.push_back(tr_.tr(Msg::of(MsgId::UiScNoneYet)));
  return out;
}

std::vector<std::string> TextReport::syscallNames(const SyscallNameList& ns) const {
  std::vector<std::string> out;
  if (ns.bsd.empty() && ns.mach.empty()) { out.push_back(tr_.tr(Msg::of(MsgId::UiScNamesNone))); return out; }
  if (!ns.bsd.empty()) {
    out.push_back(tr_.tr(Msg::of(MsgId::UiScNamesBsd).num("n", (int64_t)ns.bsd.size())));
    for (const auto& n : ns.bsd) out.push_back("  " + n);
  }
  if (!ns.mach.empty()) {
    out.push_back(tr_.tr(Msg::of(MsgId::UiScNamesMach).num("n", (int64_t)ns.mach.size())));
    for (const auto& n : ns.mach) out.push_back("  " + n);
  }
  return out;
}

std::vector<std::string> TextReport::breakpoints(const std::vector<BreakpointInfo>& bps,
                                                 const std::vector<PendingNameInfo>& reserved) const {
  std::vector<std::string> out;
  out.push_back(tr_.tr(Msg::of(MsgId::UiBpCount).num("n", (int64_t)bps.size())));
  std::string en = tr_.tr(Msg::of(MsgId::UiEnabled)), dis = tr_.tr(Msg::of(MsgId::UiDisabled));
  for (const auto& b : bps) {
    const char* k = b.kind == BpKind::Soft ? "SW" : b.kind == BpKind::HwExec ? "HW" : "WATCH";
    const char* on = b.enabled ? en.c_str() : dis.c_str();
    char line[256];
    if (b.kind == BpKind::Watch)
      snprintf(line, sizeof(line), "#%d  %-5s %s  %s  size=%d %s%s  hits=%llu  %s", b.id, k, hx12(b.addr).c_str(),
               on, b.watchSize, b.onRead ? "r" : "", b.onWrite ? "w" : "",
               (unsigned long long)b.hits, b.symbol.c_str());
    else
      snprintf(line, sizeof(line), "#%d  %-5s %s  %s  hits=%llu  %s", b.id, k, hx12(b.addr).c_str(),
               on, (unsigned long long)b.hits, b.symbol.c_str());
    out.push_back(line);
  }
  // 名前で予約した未解決ブレイク（未ロード待ち）も続けて出す。
  for (const auto& p : reserved)
    out.push_back(tr_.tr(Msg::of(MsgId::UiBpReserved).num("pid", p.pid).str("expr", p.expr)));
  if (bps.empty() && reserved.empty()) out.push_back(tr_.tr(Msg::of(MsgId::UiBpNone)));
  return out;
}

std::vector<std::string> TextReport::images(const std::vector<ImageInfo>& imgs) const {
  std::vector<std::string> out;
  out.push_back(tr_.tr(Msg::of(MsgId::UiImgCount).num("n", (int64_t)imgs.size())));
  for (const auto& im : imgs) {
    char b[400]; snprintf(b, sizeof(b), "0x%012llx  +0x%08llx  %s%s", (unsigned long long)im.loadAddr,
                          (unsigned long long)im.textSize, im.name.c_str(), im.isMain ? "  [main]" : "");
    out.push_back(b);
  }
  return out;
}

std::vector<std::string> TextReport::segments(const SegmentList& sl) const {
  std::vector<std::string> out;
  if (!sl.found) { out.push_back(tr_.tr(Msg::of(MsgId::UiImageNotFound))); return out; }
  out.push_back(tr_.tr(Msg::of(MsgId::UiSegTitle).str("image", sl.image).str("slide", hx(sl.slide))));
  for (const auto& s : sl.segments) {
    char b[256]; snprintf(b, sizeof(b), "%-16s 0x%012llx  size 0x%llx", s.name.c_str(),
                          (unsigned long long)(s.vmaddr + sl.slide), (unsigned long long)s.vmsize);
    out.push_back(b);
  }
  if (sl.segments.empty()) out.push_back(tr_.tr(Msg::of(MsgId::UiSegNone)));
  return out;
}

std::vector<std::string> TextReport::symbols(const SymbolPage& sp) const {
  std::vector<std::string> out;
  if (!sp.found) { out.push_back(tr_.tr(Msg::of(MsgId::UiImageUnknown))); return out; }
  std::string head = tr_.tr(Msg::of(MsgId::UiSymCount).str("image", sp.image).num("n", (int64_t)sp.total));
  if (sp.truncated) head += tr_.tr(Msg::of(MsgId::UiSymTruncated));
  out.push_back(head);
  for (const auto& e : sp.entries) out.push_back(hx12(e.addr) + "  " + e.name);
  if (sp.entries.empty()) out.push_back(tr_.tr(Msg::of(MsgId::UiSymNone)));
  return out;
}

std::vector<std::string> TextReport::annotations(const AnnotationList& al) const {
  std::vector<std::string> out;
  if (!al.found) { out.push_back(tr_.tr(Msg::of(MsgId::UiImageNotFound))); return out; }
  std::string head = tr_.tr(Msg::of(MsgId::UiAnnCount).str("image", al.image).num("n", (int64_t)al.annots.size()));
  head += al.path.empty() ? tr_.tr(Msg::of(MsgId::UiAnnNoUuidSuffix)) : ("  [" + al.path + "]");
  out.push_back(head);
  std::string noname = tr_.tr(Msg::of(MsgId::UiAnnNoName));
  for (const auto& a : al.annots) {
    char b[512]; snprintf(b, sizeof(b), "0x%012llx  (unslid 0x%llx)  %s%s%s", (unsigned long long)(a.unslid + al.slide),
                          (unsigned long long)a.unslid, a.name.empty() ? noname.c_str() : a.name.c_str(),
                          a.memo.empty() ? "" : "   ; ", a.memo.c_str());
    out.push_back(b);
  }
  if (al.annots.empty()) out.push_back(tr_.tr(Msg::of(MsgId::UiAnnNone)));
  return out;
}

std::vector<std::string> TextReport::examine(const ExamineResult& ex) const {
  std::vector<std::string> out;
  switch (ex.kind) {
    case ExamineKind::Classic:
      // v1 classicDump と同じ体裁: アドレス + 2 空白, 各バイト "%02x "、8 個目の後に空白 1、
      // 読めないバイトは "** "（ASCII は '?'）、末尾 " |ascii|"。
      for (const auto& l : ex.lines) {
        std::string s = hx12(l.addr) + "  ";
        std::string asc;
        for (int j = 0; j < 16; j++) {
          if (j < (int)l.bytes.size()) {
            bool ok = j < (int)l.byteOk.size() && l.byteOk[j];
            uint8_t c = l.bytes[j];
            if (ok) { char hb[4]; snprintf(hb, sizeof(hb), "%02x ", c); s += hb; asc += (c >= 0x20 && c < 0x7f) ? (char)c : '.'; }
            else { s += "** "; asc += '?'; }
          } else s += "   ";
          if (j == 7) s += " ";
        }
        out.push_back(s + " |" + asc + "|");
      }
      break;
    case ExamineKind::Values:
      // v1 と同じ: アドレス + 2 空白, 各値の後ろに 2 空白（末尾も）。読めない値は "**"。
      for (const auto& l : ex.lines) {
        std::string s = hx12(l.addr) + "  ";
        for (const auto& v : l.values) s += (v.ok ? v.text : std::string("**")) + "  ";
        out.push_back(s);
      }
      break;
    case ExamineKind::Strings:
      for (const auto& l : ex.lines) out.push_back(hx12(l.addr) + "  \"" + l.str + "\"");
      break;
    case ExamineKind::Insns:
      for (const auto& l : ex.lines) {
        // v1 x/i と同じ: アドレス + 2 空白, ニーモニックを 7 桁左詰め + 1 空白 + オペランド。
        char head[32]; snprintf(head, sizeof(head), "%-7s", l.insn.mnemonic.c_str());
        std::string s = hx12(l.insn.address) + "  " + head;
        if (!l.insn.opStr.empty()) s += " " + l.insn.opStr;
        // 直値 call/jmp の飛び先にシンボルを併記（v1 x/i と同じ "  ; sym"。注釈名も含む）。
        if (l.insn.hasCallTarget) {
          std::string t = formatSymbolName(dbg_.describe(l.insn.callTarget));
          if (!t.empty()) s += "  ; " + t;
        }
        out.push_back(s);
      }
      break;
  }
  if (out.empty()) out.push_back(tr_.tr(Msg::of(MsgId::UiExamineNone)));
  return out;
}

// v1 g_outputTitle 相当の見出し。アドレスは 0 詰めなし（v1 の "0x%llx"）。
std::string TextReport::examineTitle(const ExamineResult& ex) const {
  switch (ex.kind) {
    case ExamineKind::Insns:
      return tr_.tr(Msg::of(MsgId::UiExamineTitleDisasm).str("addr", hx(ex.addr)).num("count", ex.count));
    case ExamineKind::Strings:
      return tr_.tr(Msg::of(MsgId::UiExamineTitleStr).str("addr", hx(ex.addr)));
    case ExamineKind::Classic:
      return tr_.tr(Msg::of(MsgId::UiExamineTitleDump).str("addr", hx(ex.addr)).num("bytes", (int64_t)ex.count));
    case ExamineKind::Values:
    default: {
      char sc = ex.size == 1 ? 'b' : ex.size == 2 ? 'h' : ex.size == 4 ? 'w' : 'g';
      char spec[32]; snprintf(spec, sizeof(spec), "%d%c%c", ex.count, ex.fmt, sc);
      return tr_.tr(Msg::of(MsgId::UiExamineTitleMem).str("addr", hx(ex.addr)).str("spec", spec));
    }
  }
}

std::vector<std::string> TextReport::commandList(const std::string& prefix, bool skipBatchOnly) const {
  std::vector<std::string> out;
  for (const auto& sp : CommandInterpreter::table()) {
    if (skipBatchOnly && (sp.flags & engine::CommandSpec::BatchOnly)) continue; // TUI で : 打ちできないもの
    std::string line = std::string("  ") + prefix + sp.name;
    if (sp.args && sp.args[0]) line += std::string(" ") + sp.args;
    if (sp.help != MsgId::None) {
      std::string h = tr_.tr(Msg::of(sp.help));
      if (!h.empty()) line += "   — " + h;
    }
    out.push_back(line);
  }
  return out;
}

std::vector<std::string> TextReport::exprNote() const {
  std::vector<std::string> out;
  out.push_back("");
  out.push_back(tr_.tr(Msg::of(MsgId::UiHelpExprTitle)));
  for (MsgId m : { MsgId::UiHelpExprBasic, MsgId::UiHelpExprBases, MsgId::UiHelpExprOrder })
    out.push_back("  " + tr_.tr(Msg::of(m)));
  return out;
}

std::vector<std::string> TextReport::mapNote() const {
  std::vector<std::string> out;
  out.push_back("");
  out.push_back(tr_.tr(Msg::of(MsgId::UiHelpMapTitle)));
  for (MsgId m : { MsgId::UiHelpMapEx1, MsgId::UiHelpMapEx2, MsgId::UiHelpMapEx3, MsgId::UiHelpMapEx4 })
    out.push_back("  " + tr_.tr(Msg::of(m)));
  return out;
}

std::vector<std::string> TextReport::help() const {
  std::vector<std::string> out;
  out.push_back(tr_.tr(Msg::of(MsgId::UiHelpTitle).str("app", appName_)));
  auto cmds = commandList("");
  out.insert(out.end(), cmds.begin(), cmds.end());
  auto note = exprNote();
  out.insert(out.end(), note.begin(), note.end());
  auto mnote = mapNote();
  out.insert(out.end(), mnote.begin(), mnote.end());
  return out;
}

} // namespace ui
} // namespace ta2
