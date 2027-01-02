#include "core/TargetSession.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <functional>
#include <vector>

#include <unistd.h>
#include <dlfcn.h>
#include <libkern/OSByteOrder.h>
#include <mach/mach_vm.h>
#include <mach/vm_statistics.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>

#include "core/BranchResolver.h"
#include "core/Disassembler.h"

namespace ta2 {

TargetSession::TargetSession(SessionSink& sink)
  : sink_(sink),
    bps_(target_),
    images_(target_),
    symbols_(target_),
    dyld_(target_, bps_),
    threadNotifier_(target_, bps_, images_, symbols_),
    stepper_(target_, bps_, es_, dyld_, threadNotifier_, sink),
    scmon_(target_, stepper_, [this](uint64_t addr) { return symbolName(addr); }),
    warmer_(symbols_) {
  symbols_.setAnnotations(&annots_); // ユーザ注釈をシンボル解決に重ねる
}

TargetSession::~TargetSession() {
  detach();
}

bool TargetSession::installExceptionHandler(Msg& err) {
  return es_.install(target_.task(),
                     [this](thread_act_t t, exception_type_t e, const int64_t* c, int n) {
                       return stepper_.onException(t, e, c, n);
                     },
                     err);
}

bool TargetSession::attach(pid_t pid, Msg& err) {
  if (!target_.attach(pid, err)) return false;
  stepper_.prepare();
  if (!installExceptionHandler(err)) {
    target_.detach();
    return false;
  }
  images_.reload();
  exitMon_.start(target_.pid(), [this] { sink_.onTargetExited(); });
  warmSymbols(); // 全ライブラリのシンボルを裏で先読み・キャッシュ
  return true;
}

bool TargetSession::launch(const std::string& path, char* const argv[], Msg& err, bool keepRoot) {
  target_.setLaunchKeepRoot(keepRoot); // runroot/runasroot なら降格しない
  if (!target_.launch(path, argv, err)) return false;
  stepper_.prepare();
  if (!installExceptionHandler(err)) {
    target_.detach();
    return false;
  }
  exitMon_.start(target_.pid(), [this] { sink_.onTargetExited(); });
  // START_SUSPENDED の時点では dyld が走る前で、まだどのイメージも読み込まれていない
  //（PC は __dyld_start）。そのまま止めてもシンボルでブレイクできないので、メイン実行ファイルの
  // エントリ点に一時ブレイクを置いて走らせ、dyld 完了後（全シンボル解決済み）にそこで止める。
  uint64_t entry = findEntryPoint();
  if (entry) {
    stepper_.armEntryStop(entry);
  } else {
    // エントリ不明（LC_UNIXTHREAD のみ等）: 従来どおり現在地（dyld エントリ）で停止
    images_.reload();
    stepper_.enterInitialStop();
  }
  return true;
}

// メモリ領域を走査して MH_EXECUTE（メイン実行ファイル）の Mach-O ヘッダを見つけ、
// LC_MAIN の entryoff から実行時エントリ（= ヘッダ先頭 + entryoff）を返す。見つからなければ 0。
uint64_t TargetSession::findEntryPoint() {
  task_t task = target_.task();
  mach_vm_address_t addr = 1;
  for (int scanned = 0; scanned < 4000; scanned++) {
    mach_vm_size_t sz = 0; natural_t depth = 0;
    vm_region_submap_info_data_64_t info = {};
    mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;
    if (mach_vm_region_recurse(task, &addr, &sz, &depth, (vm_region_recurse_info_t)&info, &cnt) != KERN_SUCCESS) break;
    if (info.is_submap) { depth++; continue; }
    uint64_t base = addr;
    addr += sz; // 次の領域へ（header 読めなくても進む）
    mach_header_64 mh = {};
    if (!target_.readMemory(base, &mh, sizeof(mh))) continue;
    if (mh.magic != MH_MAGIC_64 || mh.filetype != MH_EXECUTE) continue;
    std::vector<uint8_t> lc(mh.sizeofcmds);
    if (!target_.readMemory(base + sizeof(mh), lc.data(), lc.size())) continue;
    size_t off = 0;
    for (uint32_t i = 0; i < mh.ncmds && off + sizeof(load_command) <= lc.size(); i++) {
      auto* c = reinterpret_cast<load_command*>(lc.data() + off);
      if (c->cmdsize == 0) break;
      if (c->cmd == LC_MAIN) {
        auto* e = reinterpret_cast<entry_point_command*>(lc.data() + off);
        return base + e->entryoff; // entryoff はヘッダ先頭からのオフセット（スライド込み）
      }
      off += c->cmdsize;
    }
    return 0; // メインは見つけたが LC_MAIN 無し（LC_UNIXTHREAD のみ）
  }
  return 0;
}

void TargetSession::detach() {
  scmon_.stop();   // consumer スレッドを target 破棄前に必ず止める
  warmer_.stop();  // target 破棄前に warming スレッドを必ず止める
  if (!target_.isAttached()) return;
  exitMon_.stop();
  stepper_.releaseForDetach(); // 停止の種類に応じて全ブレイクを外し、再開できる状態にする
  es_.uninstall();
  target_.detach();
  dyld_.reset(); // 次の起動/アタッチで通知フックを張り直す
  threadNotifier_.reset(); // 新スレッド追従フックも同様に張り直す
}

const Image* TargetSession::defaultLibImage() {
  if (!defaultLib_.empty()) { const Image* im = images_.byName(defaultLib_); if (im) return im; }
  return images_.mainExecutable();
}

DwarfLines* TargetSession::linesForImage(const Image& img) {
  std::string key;
  if (img.hasUuid) { char h[33]; for (int i = 0; i < 16; i++) snprintf(h + i*2, 3, "%02x", img.uuid[i]); key.assign(h, 32); }
  else key = img.path;
  auto it = lineCache_.find(key);
  if (it == lineCache_.end()) {
    DwarfLines& dl = lineCache_[key];
    dl.loadForImage(img.path, img.uuid, img.slide); // 失敗しても loaded()=false で覚えておく（再試行しない）
    return dl.loaded() ? &dl : nullptr;
  }
  return it->second.loaded() ? &it->second : nullptr;
}

bool TargetSession::sourceLineFor(uint64_t addr, SourceLoc& out) {
  const Image* im = images_.byAddress(addr);
  if (!im) return false;
  DwarfLines* dl = linesForImage(*im);
  if (!dl) return false;
  if (!dl->lookup(addr, out)) return false;
  out.text = dl->sourceText(out.path, out.line); // 読めればソース行テキストも
  return true;
}

void TargetSession::warmSymbols() {
  if (!target_.isAttached()) return;
  if (!warmer_.canStart()) return; // 無効化中・起動済みなら一覧のコピーもしない（停止のたびに呼ばれる）
  // 一覧をコピーして渡す（スレッド間でリストを共有しない）。有効/無効・一度だけ起動は SymbolWarmer 側。
  warmer_.start(images_.images(), [this](int done, int total, bool active) {
    sink_.onWarmProgress(done, total, active);
  });
}

SymbolRef TargetSession::describe(uint64_t addr) {
  return resolveAddress(images_, symbols_, &annots_, addr);
}

std::string TargetSession::symbolName(uint64_t addr) {
  return formatSymbolName(resolveAddress(images_, symbols_, nullptr, addr, /*wantMemo=*/false));
}

bool TargetSession::syscallAtStop(SyscallCall& out) {
  if (!stepper_.stopped()) return false;
  // mach_msg バッファやポインタ引数を $rbp±/<sym>+ 等へ推定解釈（describePtr を委譲）。
  return decodeSyscallAt(target_, bps_, stepper_.stopPc(), stepper_.stopState().data(), out,
                         [this](uint64_t a) { return describePtr(a); });
}

// __TEXT セグメントの内容をディスク上の Mach-O ファイルから読み直してメモリへ書き戻す（復元）。
// fat バイナリは対象 arch のスライスの先頭オフセットを fileoff に加える（v1 Session::restoreTextSegment と同一）。
size_t TargetSession::restoreTextSegment(const Image& img, std::string& err) {
  if (!target_.isAttached()) { err = "not attached"; return 0; }
  const Segment* text = nullptr;
  for (const auto& s : img.segments) if (s.name == "__TEXT") { text = &s; break; }
  if (!text) { err = img.name + ": no __TEXT segment"; return 0; }
  if (text->filesize == 0) { err = "__TEXT filesize is 0"; return 0; }

  FILE* f = fopen(img.path.c_str(), "rb");
  if (!f) { err = "cannot open file: " + img.path; return 0; }

  uint64_t sliceOff = 0; // fat(universal) なら対象 arch のスライス先頭（thin は 0）
  uint32_t magic = 0;
  if (fread(&magic, 1, 4, f) == 4 && (magic == FAT_MAGIC || magic == FAT_CIGAM ||
                                      magic == FAT_MAGIC_64 || magic == FAT_CIGAM_64)) {
    bool is64 = (magic == FAT_MAGIC_64 || magic == FAT_CIGAM_64);
    uint32_t nfat = 0; (void)fread(&nfat, 1, 4, f); nfat = OSSwapBigToHostInt32(nfat);
    cpu_type_t want = target_.arch().cpuType();
    bool found = false;
    for (uint32_t i = 0; i < nfat && i < 64; i++) {
      if (is64) {
        struct fat_arch_64 fa = {};
        if (fread(&fa, 1, sizeof(fa), f) != sizeof(fa)) break;
        if ((cpu_type_t)OSSwapBigToHostInt32(fa.cputype) == want) { sliceOff = OSSwapBigToHostInt64(fa.offset); found = true; break; }
      } else {
        struct fat_arch fa = {};
        if (fread(&fa, 1, sizeof(fa), f) != sizeof(fa)) break;
        if ((cpu_type_t)OSSwapBigToHostInt32(fa.cputype) == want) { sliceOff = OSSwapBigToHostInt32(fa.offset); found = true; break; }
      }
    }
    if (!found) { fclose(f); err = "fat binary: no slice for target arch"; return 0; }
  }

  std::vector<uint8_t> buf(text->filesize);
  if (fseeko(f, (off_t)(sliceOff + text->fileoff), SEEK_SET) != 0 ||
      fread(buf.data(), 1, buf.size(), f) != buf.size()) {
    fclose(f); err = "cannot read __TEXT from file"; return 0;
  }
  fclose(f);

  uint64_t memAddr = text->vmaddr + img.slide; // 実行時アドレス（__TEXT は通常 loadAddr に一致）
  if (!target_.writeMemory(memAddr, buf.data(), buf.size())) { err = "cannot write memory (protection)"; return 0; }
  bps_.reinstallSoftInRange(memAddr, buf.size()); // 上書きで消えたソフトブレイク(INT3)を張り直す
  return buf.size();
}

namespace {
// 文字列を引数にとる既知関数の表（v1 Session と同一）。strMask のビット i が立てば第 i 引数が C 文字列。
// handleMask: dlopen ハンドル(RTLD_*) / sizeMask: サイズ(10進) / valMask: バイト値(memset の fill)。
struct StrApi { const char* name; unsigned strMask; unsigned handleMask; unsigned sizeMask; unsigned valMask; };
const StrApi kStrApis[] = {
  {"dlsym", 1u<<1, 1u<<0}, {"dlopen", 1u<<0},
  {"strcmp",(1u<<0)|(1u<<1)}, {"strncmp",(1u<<0)|(1u<<1)}, {"strcasecmp",(1u<<0)|(1u<<1)}, {"strncasecmp",(1u<<0)|(1u<<1)},
  {"strcpy",1u<<1}, {"strncpy",1u<<1}, {"stpcpy",1u<<1}, {"strcat",(1u<<0)|(1u<<1)}, {"strncat",(1u<<0)|(1u<<1)},
  {"strlen",1u<<0}, {"strstr",(1u<<0)|(1u<<1)}, {"strcasestr",(1u<<0)|(1u<<1)}, {"strchr",1u<<0}, {"strrchr",1u<<0}, {"strdup",1u<<0},
  {"strtol",1u<<0}, {"strtoul",1u<<0}, {"strtoll",1u<<0}, {"strtod",1u<<0}, {"atoi",1u<<0}, {"atol",1u<<0}, {"atof",1u<<0},
  {"getenv",1u<<0}, {"setenv",(1u<<0)|(1u<<1)}, {"unsetenv",1u<<0}, {"putenv",1u<<0}, {"system",1u<<0}, {"popen",(1u<<0)|(1u<<1)},
  {"open",1u<<0}, {"openat",1u<<1}, {"fopen",(1u<<0)|(1u<<1)}, {"freopen",(1u<<0)|(1u<<1)}, {"access",1u<<0},
  {"stat",1u<<0}, {"lstat",1u<<0}, {"unlink",1u<<0}, {"remove",1u<<0}, {"mkdir",1u<<0}, {"rmdir",1u<<0}, {"chdir",1u<<0}, {"chmod",1u<<0},
  {"puts",1u<<0}, {"fputs",1u<<0}, {"perror",1u<<0}, {"printf",1u<<0}, {"fprintf",1u<<1}, {"sprintf",1u<<1}, {"snprintf",1u<<2},
  {"getprop",1u<<0}, {"__system_property_get",1u<<0},
  {"malloc",0,0,1u<<0}, {"valloc",0,0,1u<<0}, {"calloc",0,0,(1u<<0)|(1u<<1)}, {"realloc",0,0,1u<<1}, {"reallocf",0,0,1u<<1},
  {"aligned_alloc",0,0,(1u<<0)|(1u<<1)}, {"posix_memalign",0,0,(1u<<1)|(1u<<2)},
  {"memcpy",0,0,1u<<2}, {"memmove",0,0,1u<<2}, {"memcmp",0,0,1u<<2}, {"bcopy",0,0,1u<<2}, {"bzero",0,0,1u<<1},
  {"memset",0,0,1u<<2,1u<<1}, {"memset_chk",0,0,1u<<2,1u<<1}, {"memcpy_chk",0,0,1u<<2}, {"memmove_chk",0,0,1u<<2},
  {"strcpy_chk",1u<<1}, {"stpcpy_chk",1u<<1}, {"strcat_chk",(1u<<0)|(1u<<1)}, {"strncpy_chk",1u<<1,0,1u<<2}, {"strncat_chk",(1u<<0)|(1u<<1),0,1u<<2},
};
} // namespace

std::string TargetSession::describePtr(uint64_t addr) {
  if (!addr || !stepper_.stopped() || !target_.isAttached()) return std::string();
  Arch& a = target_.arch();
  const void* st = stepper_.stopState().data();
  uint64_t fpv = a.fp(st), spv = a.sp(st), pcv = a.pc(st);
  bool isArm = std::string(a.name()) == "arm64";
  auto off = [](int64_t d) -> std::string {
    char b[32]; snprintf(b, sizeof(b), "%s0x%llx", d < 0 ? "-" : "+", (unsigned long long)(d < 0 ? -d : d)); return b;
  };
  const int64_t WIN = 0x20000;                        // 128KB: この範囲ならフレーム内とみなす
  if (fpv) { int64_t d = (int64_t)(addr - fpv); if (d <= WIN && d >= -WIN) return std::string("$") + (isArm ? "x29" : "rbp") + off(d); }
  if (spv) { int64_t d = (int64_t)(addr - spv); if (d <= WIN && d >= -WIN) return std::string("$") + (isArm ? "sp" : "rsp") + off(d); }
  const Image* img = images_.byAddress(addr);
  if (img) {
    std::string s = symbolName(addr);
    if (!s.empty() && s != img->name) return s;       // 実シンボル（関数/データ）に当たった
    int64_t o = (int64_t)(addr - img->loadAddr);      // シンボル無し → イメージ基準
    return (img == images_.byAddress(pcv) ? std::string("current") : img->name) + off(o);
  }
  return std::string();                               // ヒープ等は未解釈（生アドレス）
}

std::string TargetSession::describeCallArgs(uint64_t target) {
  if (!stepper_.stopped() || !target_.isAttached() || target == 0) return std::string();
  Arch& a = target_.arch();
  const void* st = stepper_.stopState().data();

  std::string sym = symbolName(target);
  if (sym.empty()) return std::string();
  size_t sp = sym.find(" [");                       // " [stub]" を剥がす
  if (sp != std::string::npos) sym = sym.substr(0, sp);
  size_t plus = sym.find('+');
  if (plus != std::string::npos) sym = sym.substr(0, plus);
  while (!sym.empty() && sym[0] == '_') sym.erase(sym.begin());

  // --- Objective-C: objc_msgSend 系は 第1引数=レシーバ, 第2引数=セレクタ(SEL=メソッド名の C 文字列) ---
  {
    bool isSuper = (sym == "objc_msgSendSuper" || sym == "objc_msgSendSuper2" ||
                    sym.rfind("objc_msgSendSuper2$", 0) == 0 || sym.rfind("objc_msgSendSuper$", 0) == 0);
    bool isSelStub = sym.rfind("objc_msgSend$", 0) == 0; // arm64 セレクタスタブ ABI（名前にセレクタ）
    bool isSend = isSuper || isSelStub || sym == "objc_msgSend" ||
                  sym == "objc_msgSend_stret" || sym == "objc_msgSend_fpret";
    if (isSend) {
      std::string stubSel;
      { size_t d = sym.find('$'); if (d != std::string::npos) stubSel = sym.substr(d + 1); }
      std::string dispName = stubSel.empty() ? sym : sym.substr(0, sym.find('$'));
      auto readPtr = [&](uint64_t at, uint64_t& out) -> bool {
        out = 0; size_t n = 0; target_.readMemory(at, &out, 8, &n); return n >= 8;
      };
      auto classNameAt = [&](uint64_t addr) -> std::string {
        if (!addr) return std::string();
        std::string s = symbolName(addr);
        if (s.rfind("OBJC_CLASS_$_", 0) != 0) return std::string();
        s = s.substr(13);
        size_t p2 = s.find('+'); if (p2 != std::string::npos) s = s.substr(0, p2);
        return s;
      };
      // name→実行時アドレス（libobjc 優先で全イメージ走査）。デバッグ変数の読み取り用。
      auto symAddr = [&](const char* nm) -> uint64_t {
        if (const Image* o = images_.byName("libobjc")) { auto h = symbols_.byName(*o, nm); if (!h.empty()) return h[0]->addr; }
        for (const auto& im : images_.images()) { auto h = symbols_.byName(im, nm); if (!h.empty()) return h[0]->addr; }
        return 0;
      };
      auto readU = [&](uint64_t at, int sz) -> uint64_t {
        if (!at) return 0; uint64_t v = 0; size_t n = 0; target_.readMemory(at, &v, sz, &n); return (n >= (size_t)sz) ? v : 0;
      };
      // tagged pointer のクラス名解決。obfuscator は使わず「生ポインタ」から slot を取り出し classes[] を引く
      // （objc_object::getIsa と同じ）。__NSUnrecognizedTaggedPointer 番人なら拡張タグ ext_classes[]。
      auto taggedClassName = [&](uint64_t recv) -> std::string {
        uint64_t mask = readU(symAddr("objc_debug_taggedpointer_mask"), 8);
        if (!mask || (recv & mask) != mask) return std::string();
        uint64_t slotShift = readU(symAddr("objc_debug_taggedpointer_slot_shift"), 4);
        uint64_t slotMask = readU(symAddr("objc_debug_taggedpointer_slot_mask"), 8);
        uint64_t classesA = symAddr("objc_debug_taggedpointer_classes");
        if (!slotMask || !classesA) return std::string();
        uint64_t slot = (recv >> slotShift) & slotMask;
        std::string nm = classNameAt(readU(classesA + slot * 8, 8));
        if (nm.empty() || nm == "__NSUnrecognizedTaggedPointer") {
          uint64_t extShift = readU(symAddr("objc_debug_taggedpointer_ext_slot_shift"), 4);
          uint64_t extMask = readU(symAddr("objc_debug_taggedpointer_ext_slot_mask"), 8);
          uint64_t extA = symAddr("objc_debug_taggedpointer_ext_classes");
          if (extMask && extA) {
            uint64_t es = (recv >> extShift) & extMask;
            std::string en = classNameAt(readU(extA + es * 8, 8));
            if (!en.empty() && en != "__NSUnrecognizedTaggedPointer") return en;
          }
          return std::string();
        }
        return nm;
      };
      std::string method = stubSel;
      if (method.empty()) {
        uint64_t selp = a.callArgReg(st, 1);
        if (selp) {
          char sb[128] = {}; size_t n = 0; target_.readMemory(selp, sb, sizeof(sb) - 1, &n);
          for (size_t i = 0; i < sizeof(sb) - 1 && sb[i]; i++) {
            unsigned char c = (unsigned char)sb[i];
            if (!isprint(c)) { method.clear(); break; }
            method += (char)c; if (method.size() > 80) break;
          }
        }
      }
      uint64_t recv = a.callArgReg(st, 0);
      std::string cls; char kind = ' ';
      if (isSuper) {
        uint64_t sup = 0;
        if (recv && readPtr(recv + 8, sup)) { cls = classNameAt(sup); kind = '-'; }
      } else {
        cls = classNameAt(recv);
        if (!cls.empty()) kind = '+';
        else {
          std::string tc = taggedClassName(recv); // tagged pointer を先に解決
          if (!tc.empty()) { cls = tc; kind = '-'; }
          else { uint64_t isa = 0; if (recv && readPtr(recv, isa)) { cls = classNameAt(isa & a.objcIsaMask()); if (!cls.empty()) kind = '-'; } }
        }
      }
      if (method.empty() && cls.empty()) return std::string();
      char rb[24]; snprintf(rb, sizeof(rb), "0x%llx", (unsigned long long)recv);
      std::string out = dispName + "  ";
      if (kind != ' ') out += kind;
      out += "[" + (cls.empty() ? std::string(rb) : cls) + " " + (method.empty() ? std::string("?") : method) + "]";
      return out;
    }
  }

  const StrApi* api = nullptr;
  for (const auto& s : kStrApis) if (sym == s.name) { api = &s; break; }
  if (!api) return std::string();

  auto cstr = [&](uint64_t p) -> std::string {
    if (!p) return "NULL";
    char buf[128] = {}; size_t n = 0;
    if (!target_.readMemory(p, buf, sizeof(buf) - 1, &n) && n == 0) return "?";
    std::string out = "\"";
    for (size_t i = 0; i < sizeof(buf) - 1 && buf[i]; i++) {
      unsigned char c = (unsigned char)buf[i];
      if (c == '\n') out += "\\n"; else if (c == '\t') out += "\\t";
      else if (isprint(c)) out += (char)c; else { char h[5]; snprintf(h, sizeof(h), "\\x%02x", c); out += h; }
      if (out.size() > 80) { out += "…"; break; }
    }
    return out + "\"";
  };
  auto dlHandle = [](uint64_t v) -> const char* {
    if (v == (uint64_t)(intptr_t)RTLD_NEXT)    return "RTLD_NEXT";
    if (v == (uint64_t)(intptr_t)RTLD_DEFAULT) return "RTLD_DEFAULT";
    if (v == (uint64_t)(intptr_t)RTLD_SELF)    return "RTLD_SELF";
#ifdef RTLD_MAIN_ONLY
    if (v == (uint64_t)(intptr_t)RTLD_MAIN_ONLY) return "RTLD_MAIN_ONLY";
#endif
    return nullptr;
  };


  unsigned any = api->strMask | api->handleMask | api->sizeMask | api->valMask;
  int maxArg = 0;
  for (int i = 0; i < 6; i++) if (any & (1u << i)) maxArg = i;
  std::string args;
  for (int i = 0; i <= maxArg; i++) {
    if (i) args += ", ";
    uint64_t v = a.callArgReg(st, i);
    char hex[24]; snprintf(hex, sizeof(hex), "0x%llx", (unsigned long long)v);
    const char* hc = (api->handleMask & (1u << i)) ? dlHandle(v) : nullptr;
    if (api->strMask & (1u << i)) args += std::string(hex) + " " + cstr(v);
    else if (hc) args += hc;
    else if (api->sizeMask & (1u << i)) args += std::to_string((unsigned long long)v);
    else if (api->valMask & (1u << i)) {
      unsigned b = (unsigned)(v & 0xff);
      char vb[24]; snprintf(vb, sizeof(vb), "%u", b); args += vb;
      if (isprint(b)) { args += " '"; args += (char)b; args += "'"; }
    } else { // ポインタ/アドレス引数: 生アドレス＋推定解釈（当たれば "(…)" を添える）
      std::string interp = describePtr(v);
      args += std::string(hex) + (interp.empty() ? std::string() : (" (" + interp + ")"));
    }
  }
  return sym + "(" + args + ")";
}

std::string TargetSession::callAnnotationAtStop() {
  if (!stepper_.stopped() || !target_.isAttached()) return std::string();
  uint64_t pc = stepper_.stopPc();
  uint8_t code[16] = {}; size_t got = 0;
  if (!target_.readMemory(pc, code, sizeof(code), &got) || !got) return std::string();
  bps_.maskInto(pc, code, got); // bp 上の call は BRK/INT3 に化けているので元命令に戻してから判定
  Disassembler dis(target_.arch());
  auto in = dis.disasm(code, got, pc, 1);
  if (in.empty() || in[0].kind != InsnKind::Call) return std::string();
  uint64_t tgt = 0;
  if (in[0].hasCallTarget) tgt = in[0].callTarget;
  else if (in[0].indirect) { if (!resolveIndirectTarget(target_, in[0], stepper_.stopState().data(), tgt)) return std::string(); }
  else return std::string();
  return describeCallArgs(tgt);
}

TargetSession::NonZeroResult TargetSession::scanNonZero(uint64_t start, uint64_t size) {
  NonZeroResult r;
  std::vector<uint8_t> buf(64 * 1024);
  uint64_t off = 0;
  while (off < size) {
    size_t chunk = (size_t)std::min<uint64_t>(buf.size(), size - off);
    size_t got = 0;
    target_.readMemory(start + off, buf.data(), chunk, &got);
    for (size_t i = 0; i < got; i++) {
      r.scanned++;
      if (buf[i]) { r.count++; if (!r.any) { r.any = true; r.firstAddr = start + off + i; r.firstVal = buf[i]; } }
    }
    if (got < chunk) { r.truncated = true; break; } // 読めない領域に到達
    off += chunk;
  }
  return r;
}

bool TargetSession::evalReadRegister(const std::string& loweredName, uint64_t& out) {
  return target_.arch().readRegisterByName(stepper_.stopState().data(), loweredName, out);
}

// ===== DWARF 型による構造体ダンプ（:struct / :types。v1 main.cpp の dw* 一式を移植） =====
namespace {

// typedef/const/volatile を剥がして実体の型へ（循環ガード付き）。
const DwType* dwStrip(const DwarfTypes* tt, const DwType* t) {
  for (int g = 0; t && g < 64; g++) {
    if (t->kind == DwType::Typedef || t->kind == DwType::Const || t->kind == DwType::Volatile)
      t = tt->at(t->ref);
    else break;
  }
  return t;
}
// 型の表示名（int / char * / struct Foo / Foo[8] など）。
std::string dwTypeName(const DwarfTypes* tt, const DwType* t, int depth = 0) {
  if (!t) return "void";
  if (depth > 16) return "...";
  switch (t->kind) {
    case DwType::Base: return t->name.empty() ? "?" : t->name;
    case DwType::Typedef: return t->name.empty() ? dwTypeName(tt, tt->at(t->ref), depth + 1) : t->name;
    case DwType::Const: return "const " + dwTypeName(tt, tt->at(t->ref), depth + 1);
    case DwType::Volatile: return "volatile " + dwTypeName(tt, tt->at(t->ref), depth + 1);
    case DwType::Pointer: return dwTypeName(tt, tt->at(t->ref), depth + 1) + " *";
    case DwType::Struct: return "struct " + (t->name.empty() ? std::string("{…}") : t->name);
    case DwType::Union: return "union " + (t->name.empty() ? std::string("{…}") : t->name);
    case DwType::Class: return t->name.empty() ? std::string("class{…}") : t->name;
    case DwType::Enum: return "enum " + (t->name.empty() ? std::string("{…}") : t->name);
    case DwType::Array: { std::string e = dwTypeName(tt, tt->at(t->ref), depth + 1);
      return e + "[" + (t->arrayCount ? std::to_string(t->arrayCount) : std::string()) + "]"; }
    default: return "?";
  }
}
uint64_t dwSizeOf(const DwarfTypes* tt, const DwType* t) {
  const DwType* s = dwStrip(tt, t);
  if (!s) return 0;
  if (s->kind == DwType::Array) { uint64_t es = dwSizeOf(tt, tt->at(s->ref)); return es * s->arrayCount; }
  return s->byteSize;
}
uint64_t dwReadUInt(const uint8_t* p, int n) { uint64_t v = 0; for (int i = 0; i < n && i < 8; i++) v |= (uint64_t)p[i] << (8*i); return v; }
// 基本型/ポインタ/enum のスカラ値を整形。describe はポインタ注記用（空可）。
std::string dwFormatScalar(const DwarfTypes* tt, const DwType* s, const uint8_t* p,
                           const std::function<std::string(uint64_t)>& describe) {
  char b[160];
  if (s->kind == DwType::Pointer) {
    uint64_t v = dwReadUInt(p, s->byteSize ? (int)s->byteSize : 8);
    std::string w = v ? describe(v) : std::string();
    snprintf(b, sizeof(b), "0x%llx", (unsigned long long)v);
    return std::string(b) + (w.empty() ? "" : ("  " + w));
  }
  if (s->kind == DwType::Enum) {
    int n = s->byteSize ? (int)s->byteSize : 4;
    uint64_t u = dwReadUInt(p, n); int64_t sv = u;
    if (n < 8 && (u & (1ULL << (n*8 - 1)))) sv = u | ~((1ULL << (n*8)) - 1);
    for (const auto& e : s->enums) if (e.value == sv) return e.name + " (" + std::to_string(sv) + ")";
    return std::to_string(sv);
  }
  int n = s->byteSize ? (int)s->byteSize : 4;
  uint64_t u = dwReadUInt(p, n);
  switch (s->encoding) {
    case 0x02: return u ? "true" : "false";
    case 0x04: { if (n == 4) { float f; uint32_t x=(uint32_t)u; memcpy(&f,&x,4); snprintf(b,sizeof(b),"%g",(double)f); }
                 else { double d; memcpy(&d,&u,8); snprintf(b,sizeof(b),"%g",d); } return b; }
    case 0x06: case 0x08: { uint8_t c=(uint8_t)u;
                 if (c>=0x20 && c<0x7f) snprintf(b,sizeof(b),"0x%02x '%c'",c,(char)c); else snprintf(b,sizeof(b),"0x%02x",c); return b; }
    case 0x05: { int64_t sv=u; if (n<8 && (u & (1ULL<<(n*8-1)))) sv = u | ~((1ULL<<(n*8))-1);
                 snprintf(b,sizeof(b),"%lld (0x%llx)",(long long)sv,(unsigned long long)u); return b; }
    case 0x07: snprintf(b,sizeof(b),"%llu (0x%llx)",(unsigned long long)u,(unsigned long long)u); return b;
    case 0x01: snprintf(b,sizeof(b),"0x%llx",(unsigned long long)u); return b;
    default:   snprintf(b,sizeof(b),"0x%llx",(unsigned long long)u); return b;
  }
}
bool dwIsCharBase(const DwType* s) {
  return s && s->kind == DwType::Base && (s->encoding == 0x06 || s->encoding == 0x08 ||
         (s->byteSize == 1 && (s->name == "char" || s->name == "signed char" || s->name == "unsigned char")));
}
const int kDwMaxDepth = 6, kDwArrayCap = 32, kDwLineCap = 4000;
// 1 つの値（スカラ/構造体/共用体/配列/ビットフィールド）を off から整形して out へ。
// v2 の DwType は基底クラス(bases)を持たないため、継承展開は行わない（メンバのみ）。
void dwEmit(std::vector<std::string>& out, const DwarfTypes* tt, const DwType* t,
            const uint8_t* buf, const std::vector<char>& ok, size_t off,
            const std::string& label, int indent, int depth,
            const std::function<std::string(uint64_t)>& describe) {
  if ((int)out.size() >= kDwLineCap) return;
  std::string pad(indent, ' ');
  const DwType* s = dwStrip(tt, t);
  if (!s) { out.push_back(pad + label + " = <型不明>"); return; }
  if (s->kind == DwType::Struct || s->kind == DwType::Union || s->kind == DwType::Class) {
    out.push_back(pad + label + " {");
    if (depth >= kDwMaxDepth) { out.push_back(pad + "  …（深さ上限）"); out.push_back(pad + "}"); return; }
    for (const auto& m : s->members) {
      std::string nm = m.name.empty() ? std::string("(無名)") : m.name;
      if (m.isBit) {
        uint64_t bitpos = (uint64_t)m.offset * 8 + (uint64_t)m.bitOffset;
        uint64_t val = 0; bool rdok = true;
        for (int i = 0; i < m.bitSize; i++) { uint64_t bp = bitpos + i; size_t byi = off + bp/8;
          if (byi >= ok.size() || !ok[byi]) { rdok = false; break; }
          if (buf[byi] >> (bp%8) & 1) val |= (1ULL << i); }
        char bl[96]; snprintf(bl, sizeof(bl), "+0x%llx %s %s", (unsigned long long)(bitpos/8),
                              dwTypeName(tt, tt->at(m.type)).c_str(), nm.c_str());
        out.push_back(pad + "  " + std::string(bl) + " : " + std::to_string(m.bitSize) + "ビット = "
                      + (rdok ? std::to_string(val) : std::string("<読めない>")));
        continue;
      }
      char hb[96]; snprintf(hb, sizeof(hb), "+0x%llx %s", (unsigned long long)m.offset, dwTypeName(tt, tt->at(m.type)).c_str());
      dwEmit(out, tt, tt->at(m.type), buf, ok, off + m.offset, std::string(hb) + " " + nm, indent + 2, depth + 1, describe);
      if ((int)out.size() >= kDwLineCap) { out.push_back(pad + "  …（出力上限）"); break; }
    }
    out.push_back(pad + "}");
    return;
  }
  if (s->kind == DwType::Array) {
    const DwType* elem = tt->at(s->ref);
    const DwType* es = dwStrip(tt, elem);
    uint64_t esz = dwSizeOf(tt, elem);
    uint64_t cnt = s->arrayCount;
    if (dwIsCharBase(es)) {
      std::string str; bool rdok = true;
      for (uint64_t i = 0; i < cnt && i < 4096; i++) { size_t bi = off + i; if (bi >= ok.size() || !ok[bi]) { rdok = false; break; }
        uint8_t c = buf[bi]; if (c == 0) break; str += (c >= 0x20 && c < 0x7f) ? (char)c : '.'; }
      out.push_back(pad + label + " = \"" + str + "\"" + (rdok ? "" : " …<一部読めない>"));
      return;
    }
    out.push_back(pad + label + " {");
    if (depth >= kDwMaxDepth || esz == 0) { out.push_back(pad + "  …"); out.push_back(pad + "}"); return; }
    for (uint64_t i = 0; i < cnt && i < (uint64_t)kDwArrayCap; i++) {
      dwEmit(out, tt, elem, buf, ok, off + (size_t)(i*esz), "[" + std::to_string(i) + "]", indent + 2, depth + 1, describe);
      if ((int)out.size() >= kDwLineCap) break;
    }
    if (cnt > (uint64_t)kDwArrayCap) out.push_back(pad + "  …（" + std::to_string(cnt) + " 要素中 " + std::to_string(kDwArrayCap) + " まで）");
    out.push_back(pad + "}");
    return;
  }
  uint64_t sz = s->byteSize ? s->byteSize : (s->kind == DwType::Pointer ? 8 : 4);
  bool rdok = true;
  for (uint64_t i = 0; i < sz; i++) { size_t bi = off + i; if (bi >= ok.size() || !ok[bi]) { rdok = false; break; } }
  out.push_back(pad + label + " = " + (rdok ? dwFormatScalar(tt, s, buf + off, describe) : std::string("<読めない>")));
}

} // namespace

void TargetSession::readMemoryTolerant(uint64_t addr, uint8_t* buf, std::vector<char>& readable, size_t len) {
  readable.assign(len, 0);
  int ps = getpagesize(); if (ps <= 0) ps = 4096;
  size_t i = 0;
  while (i < len) {
    uint64_t a = addr + i;
    size_t toEnd = (size_t)ps - (size_t)(a % (uint64_t)ps);
    size_t chunk = std::min(len - i, toEnd);
    size_t got = 0;
    if (target_.readMemory(a, buf + i, chunk, &got) && got == chunk)
      for (size_t k = 0; k < chunk; k++) readable[i + k] = 1;
    i += chunk;
  }
}

const DwType* TargetSession::findType(const std::string& name, const DwarfTypes*& owner, uint64_t addrHint) {
  owner = nullptr;
  auto tryImg = [&](const Image* im) -> const DwType* {
    if (!im) return nullptr;
    DwarfLines* dl = linesForImage(*im);
    if (!dl) return nullptr;
    const DwType* t = dl->types().byName(name);
    if (t) { owner = &dl->types(); return t; }
    return nullptr;
  };
  if (const DwType* t = tryImg(defaultLibImage())) return t;
  if (addrHint) if (const DwType* t = tryImg(images_.byAddress(addrHint))) return t;
  for (const auto& im : images_.images()) if (const DwType* t = tryImg(&im)) return t;
  return nullptr;
}

std::vector<std::string> TargetSession::typeNames(const std::string& imgName, const std::string& filter) {
  std::vector<std::string> out;
  const Image* im = imgName.empty() ? images_.mainExecutable() : images_.byName(imgName);
  if (!im) return out;
  DwarfLines* dl = linesForImage(*im);
  if (!dl) return out;
  std::vector<std::string> all;
  dl->types().names(all);
  std::string lf = filter;
  std::transform(lf.begin(), lf.end(), lf.begin(), [](unsigned char c){ return (char)std::tolower(c); });
  for (auto& n : all) {
    if (!lf.empty()) {
      std::string h = n; std::transform(h.begin(), h.end(), h.begin(), [](unsigned char c){ return (char)std::tolower(c); });
      if (h.find(lf) == std::string::npos) continue;
    }
    out.push_back(n);
  }
  std::sort(out.begin(), out.end());
  return out;
}

// ===== :what（アドレスの正体推定。v1 Session::whatIs とヘルパを移植） =====
namespace {
bool isMallocTag(unsigned t) { return t >= VM_MEMORY_MALLOC && t <= VM_MEMORY_MALLOC_NANO; }
std::string userTagName(unsigned t) {
  switch (t) {
    case 0:                              return "";
    case VM_MEMORY_STACK:                return "スタック";
    case VM_MEMORY_MALLOC:               return "malloc";
    case VM_MEMORY_MALLOC_TINY:          return "malloc(tiny)";
    case VM_MEMORY_MALLOC_SMALL:         return "malloc(small)";
    case VM_MEMORY_MALLOC_LARGE:         return "malloc(large)";
    case VM_MEMORY_MALLOC_HUGE:          return "malloc(huge)";
    case VM_MEMORY_MALLOC_NANO:          return "malloc(nano)";
    case VM_MEMORY_REALLOC:              return "realloc";
    case VM_MEMORY_MALLOC_LARGE_REUSABLE:return "malloc(large/reusable)";
    case VM_MEMORY_GUARD:                return "ガードページ";
    case VM_MEMORY_SHARED_PMAP:          return "共有";
    case VM_MEMORY_DYLIB:                return "dylib";
    case VM_MEMORY_DYLD:                 return "dyld";
    case VM_MEMORY_DYLD_MALLOC:          return "dyld(malloc)";
    case VM_MEMORY_OS_ALLOC_ONCE:        return "os_alloc_once";
    case VM_MEMORY_FOUNDATION:           return "Foundation";
    case VM_MEMORY_COREGRAPHICS:         return "CoreGraphics";
    case VM_MEMORY_TCMALLOC:             return "tcmalloc/pthread";
    default: { char b[24]; snprintf(b, sizeof(b), "tag %u", t); return b; }
  }
}
std::string protStr(int prot) {
  char b[4];
  b[0] = (prot & VM_PROT_READ)    ? 'r' : '-';
  b[1] = (prot & VM_PROT_WRITE)   ? 'w' : '-';
  b[2] = (prot & VM_PROT_EXECUTE) ? 'x' : '-';
  b[3] = 0;
  return b;
}
std::string sectionCategory(const std::string& seg, const std::string& sec, uint32_t flags) {
  const uint32_t typ = flags & SECTION_TYPE;
  if (sec == "__text")                            return "コード（関数本体 __text）";
  if (sec == "__stubs" || sec == "__auth_stubs")  return "シンボルスタブ（PLT 相当）";
  if (sec == "__stub_helper")                     return "スタブヘルパ";
  if (seg == "__TEXT" && (flags & S_ATTR_PURE_INSTRUCTIONS)) return "コード（__TEXT 実行領域）";
  if (sec == "__cstring" || sec == "__ustring")   return "文字列定数";
  if (sec == "__const")                           return (seg == "__TEXT") ? "読み取り専用定数" : "定数データ（const）";
  if (sec == "__cfstring")                        return "CFString 定数";
  if (sec == "__got" || sec == "__auth_got" || typ == S_NON_LAZY_SYMBOL_POINTERS) return "GOT（非遅延シンボルポインタ表）";
  if (sec == "__la_symbol_ptr" || typ == S_LAZY_SYMBOL_POINTERS) return "遅延シンボルポインタ表";
  if (sec == "__mod_init_func" || typ == S_MOD_INIT_FUNC_POINTERS) return "初期化関数ポインタ表（グローバルコンストラクタ）";
  if (sec == "__mod_term_func" || typ == S_MOD_TERM_FUNC_POINTERS) return "終了関数ポインタ表";
  if (sec == "__bss" || typ == S_ZEROFILL || typ == S_GB_ZEROFILL) return "可変データ（未初期化 .bss）";
  if (sec == "__common")                          return "可変データ（common）";
  if (sec == "__data")                            return "可変データ（グローバル/静的）";
  if (seg == "__DATA_CONST")                      return "定数データ（__DATA_CONST）";
  if (seg == "__DATA")                            return "データ（__DATA）";
  if (seg == "__LINKEDIT")                        return "リンク情報（シンボル表/再配置 __LINKEDIT）";
  if (seg == "__TEXT")                            return "読み取り専用（__TEXT）";
  return seg + "," + sec;
}
} // namespace

bool TargetSession::regionOf(uint64_t addr, RegionInfo& out) {
  task_t task = target_.task();
  if (!task) return false;
  mach_vm_address_t a = addr; mach_vm_size_t sz = 0; natural_t depth = 0;
  for (int i = 0; i < 64; i++) {
    vm_region_submap_info_data_64_t info = {};
    mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;
    kern_return_t kr = mach_vm_region_recurse(task, &a, &sz, &depth, (vm_region_recurse_info_t)&info, &cnt);
    if (kr != KERN_SUCCESS) return false;
    if (info.is_submap) { depth++; continue; }
    if (addr < a || addr >= a + sz) return false; // addr は穴（未マップ）
    out.ok = true; out.base = a; out.size = sz; out.prot = info.protection;
    out.userTag = info.user_tag; out.shareMode = info.share_mode;
    return true;
  }
  return false;
}

std::vector<std::string> TargetSession::whatIs(uint64_t addr) {
  std::vector<std::string> out;
  auto push = [&](const std::string& k, const std::string& v) { out.push_back("  " + k + ": " + v); };
  { char hdr[48]; snprintf(hdr, sizeof(hdr), "0x%llx の正体:", (unsigned long long)addr); out.push_back(hdr); }

  auto isCode = [&](uint64_t a) -> bool {
    if (const Image* im = images_.byAddress(a)) {
      if (im->containsStub(a)) return true;
      if (const Section* sc = im->sectionAt(a))
        return sc->seg == "__TEXT" && ((sc->flags & S_ATTR_PURE_INSTRUCTIONS) || sc->name == "__text");
      if (const Segment* sg = im->segmentAt(a)) return (sg->initprot & VM_PROT_EXECUTE) != 0;
      return false;
    }
    RegionInfo r; return regionOf(a, r) && (r.prot & VM_PROT_EXECUTE);
  };
  auto readCStr = [&](uint64_t a, size_t maxLen) -> std::string {
    std::string s; char c;
    for (size_t i = 0; i < maxLen; i++) {
      if (!target_.readMemory(a + i, &c, 1) || c == 0) break;
      s += ((unsigned char)c < 0x20 && c != '\t') ? '.' : c;
    }
    return s;
  };
  auto cstrIfString = [&](uint64_t a) -> std::string {
    const Image* im = images_.byAddress(a);
    const Section* s = im ? im->sectionAt(a) : nullptr;
    if (s && (s->name == "__cstring" || s->name == "__ustring")) return readCStr(a, 72);
    return std::string();
  };
  auto looksLikeVtable = [&](uint64_t p, int& count) -> bool {
    count = 0;
    const Image* iv = images_.byAddress(p);
    const Section* vs = iv ? iv->sectionAt(p) : nullptr;
    bool vdata = vs && (vs->name == "__const" || vs->seg == "__DATA" || vs->seg == "__DATA_CONST");
    if (!vdata) return false;
    for (int i = 0; i < 4; i++) {
      uint64_t q = 0;
      if (!target_.readMemory(p + (uint64_t)i * 8, &q, 8) || !q || !isCode(q)) break;
      count++;
    }
    return count >= 2;
  };
  auto classNameForVtable = [&](uint64_t p) -> std::string {
    const Image* iv = images_.byAddress(p);
    if (iv) {
      const Symbol* s = symbols_.byAddress(*iv, p);
      if (s && (p - s->addr) < 0x400) {
        std::string dn = symbols_.displayName(*s);
        if (dn.rfind("vtable for ", 0) == 0) return dn.substr(std::string("vtable for ").size());
      }
      char nb[32]; snprintf(nb, sizeof(nb), "CPP%llx", (unsigned long long)(p - iv->loadAddr));
      return nb;
    }
    char nb[40]; snprintf(nb, sizeof(nb), "CPP@0x%llx", (unsigned long long)p);
    return nb;
  };

  const Image* img = images_.byAddress(addr);
  RegionInfo reg; bool haveReg = regionOf(addr, reg);

  if (img) {
    { char off[64]; snprintf(off, sizeof(off), "%s +0x%llx", img->name.c_str(),
                             (unsigned long long)(addr - img->loadAddr)); push("所在", off); }
    if (img->containsStub(addr)) {
      std::string t = symbols_.stubTarget(*img, addr);
      push("区分", "シンボルスタブ（PLT 相当）");
      if (!t.empty()) push("解決先", t);
    } else {
      const Section* sc = img->sectionAt(addr);
      const Segment* sg = img->segmentAt(addr);
      std::string segsec = sg ? sg->name : std::string("?");
      if (sc) segsec += "," + sc->name;
      push("セグメント/セクション", segsec);
      push("区分", sc ? sectionCategory(sc->seg, sc->name, sc->flags)
                      : (sg ? sectionCategory(sg->name, "", 0) : std::string("不明")));
      const Symbol* sym = symbols_.byAddress(*img, addr);
      const Section* symSec = sym ? img->sectionAt(sym->addr) : nullptr;
      if (sym && (symSec == sc || sym->addr == addr)) {
        std::string dn = symbols_.displayName(*sym);
        char ob[32]; snprintf(ob, sizeof(ob), "+0x%llx", (unsigned long long)(addr - sym->addr));
        push("シンボル", dn + ob);
        if (dn.rfind("vtable for ", 0) == 0)
          push("種別", "C++ vtable（" + dn.substr(std::string("vtable for ").size()) + "）");
        else if (dn.rfind("typeinfo for ", 0) == 0)
          push("種別", "C++ typeinfo（" + dn.substr(std::string("typeinfo for ").size()) + "）");
      }
      if (sc && (sc->name == "__cstring" || sc->name == "__ustring")) {
        std::string str = readCStr(addr, 72);
        if (!str.empty()) push("文字列", "\"" + str + "\"");
      }
      if (sc && sc->seg == "__TEXT" && (sc->name == "__text" || (sc->flags & S_ATTR_PURE_INSTRUCTIONS))) {
        SourceLoc loc;
        if (sourceLineFor(addr, loc)) push("ソース", loc.file + ":" + std::to_string(loc.line));
      }
    }
    if (const Annot* a = annots_.atExact(*img, addr))
      if (!a->memo.empty()) push("メモ", a->memo);
  } else if (haveReg) {
    char rb[96]; snprintf(rb, sizeof(rb), "0x%llx–0x%llx  %s", (unsigned long long)reg.base,
                          (unsigned long long)(reg.base + reg.size), protStr(reg.prot).c_str());
    std::string tag = userTagName(reg.userTag);
    std::string cat = (reg.userTag == VM_MEMORY_STACK) ? "スタック"
                    : isMallocTag(reg.userTag)         ? "ヒープ（malloc）"
                    : (reg.prot & VM_PROT_EXECUTE)     ? "無名実行メモリ（JIT?）"
                    : (reg.prot & VM_PROT_WRITE)       ? "無名データ" : "無名（読み取り専用）";
    push("区分", cat + (tag.empty() ? "" : ("  [" + tag + "]")));
    push("リージョン", rb);
    auto ths = target_.threads();
    std::vector<uint8_t> stbuf(target_.arch().threadStateCount() * sizeof(natural_t));
    for (size_t i = 0; i < ths.size(); i++) {
      if (!target_.getThreadState(ths[i], stbuf.data())) continue;
      uint64_t sp = target_.arch().sp(stbuf.data());
      RegionInfo sr;
      if (regionOf(sp, sr) && sr.base == reg.base) {
        char d[96];
        if (addr >= sp) snprintf(d, sizeof(d), "スレッド %zu のスタック（sp+0x%llx）", i + 1, (unsigned long long)(addr - sp));
        else            snprintf(d, sizeof(d), "スレッド %zu のスタック（sp-0x%llx・未使用側）", i + 1, (unsigned long long)(sp - addr));
        push("詳細", d);
        break;
      }
    }
  } else {
    push("区分", "未マップ（どのリージョンにも属さない無効アドレス）");
    return out;
  }

  if (!isCode(addr) && cstrIfString(addr).empty()) {
    uint64_t v = 0;
    if (target_.readMemory(addr, &v, sizeof(v)) && v) {
      char vb[32]; snprintf(vb, sizeof(vb), "0x%llx", (unsigned long long)v);
      std::string shown;
      std::string str = isCode(v) ? std::string() : cstrIfString(v);
      if (!str.empty())      shown = "  文字列定数 → \"" + str + "\"";
      else {
        std::string dv = describePtr(v);
        shown = (dv.empty() ? "" : ("  " + dv)) + (isCode(v) ? "  （関数ポインタ?）" : "");
      }
      push("値(*addr)", std::string(vb) + shown);
      int vt = 0;
      if (looksLikeVtable(v, vt)) {
        std::string cls = classNameForVtable(v);
        const Image* iv = images_.byAddress(v);
        char db[192];
        snprintf(db, sizeof(db), "C++ オブジェクト（class %s）  vtable=0x%llx%s%s（先頭 %d 個以上が関数）",
                 cls.c_str(), (unsigned long long)v, iv ? " @" : "", iv ? iv->name.c_str() : "", vt);
        push("推定", db);
      }
    }
    int selfVt = 0;
    if (looksLikeVtable(addr, selfVt)) {
      std::string cls = classNameForVtable(addr);
      char cb[128]; snprintf(cb, sizeof(cb), "C++ vtable（class %s・先頭 %d 個以上が関数を指す）", cls.c_str(), selfVt);
      push("推定", cb);
    }
  }
  return out;
}

// ===== :str（libc++ std::string の SSO 復号。既定／alternate 両レイアウト対応） =====
// オブジェクトは 24 バイト。libc++ には 2 つの文字列レイアウトがある:
//   既定(Apple 現行):  long = [cap(+0)][size(+8)][char* data(+16)]  /  short = 先頭バイト=size<<1・文字は +1 から。
//   alternate:         long = [char* data(+0)][size(+8)][cap(+16)]  /  short = 文字は +0 から・末尾バイト(+23)=size。
// long では size は両方とも +8（中央）に固定で、データポインタの位置だけ +16（既定）/ +0（alternate）と入れ替わる。
// フラグビットはレイアウト／libc++ 版で位置が揺れるので信用せず、「そのワードをポインタとして size バイト読めるか」
// を実地判定に使う（+16 → +0 の順。既定文字列は常に +16 で当たるので既定挙動は不変）。短い文字列は両様を試す。
std::vector<std::string> TargetSession::cxxString(uint64_t addr, bool asBytes, std::string& err) {
  std::vector<std::string> out;
  uint8_t raw[24] = {0}; size_t got = 0;
  if (!target_.readMemory(addr, raw, sizeof(raw), &got) || got < sizeof(raw)) {
    err = "オブジェクト(24 バイト)を読めません"; return out;
  }
  auto rd64 = [&](int off) { uint64_t v = 0; for (int i = 0; i < 8; i++) v |= (uint64_t)raw[off + i] << (8 * i); return v; };
  // 内容 p[0..n) を見出し header の後に描画。asBytes=false は引用文字列 1 行、true は hex＋ASCII ダンプ
  // （base = 内容先頭の実アドレス。x のクラシックダンプと同体裁: 12 桁アドレス・8 バイト目後にひと空白・ASCII ガター）。
  auto emit = [&](const std::string& header, const uint8_t* p, size_t n, uint64_t base, bool truncated) {
    out.push_back(header);
    if (!asBytes) {
      std::string s = "\"";
      for (size_t i = 0; i < n; i++) { uint8_t c = p[i];
        if (c == '\\' || c == '"') { s += '\\'; s += (char)c; }
        else if (c >= 0x20 && c != 0x7f) s += (char)c;
        else { char b[8]; snprintf(b, sizeof(b), "\\x%02x", c); s += b; } }
      s += "\""; out.push_back(s + (truncated ? "  …(切り詰め)" : ""));
      return;
    }
    if (n == 0) { out.push_back("(空)"); return; }
    for (size_t off = 0; off < n; off += 16) {
      char head[24]; snprintf(head, sizeof(head), "0x%012llx  ", (unsigned long long)(base + off));
      std::string line = head, asc;
      for (int j = 0; j < 16; j++) {
        if (off + (size_t)j < n) { uint8_t c = p[off + j]; char b[4]; snprintf(b, sizeof(b), "%02x ", c);
          line += b; asc += (c >= 0x20 && c < 0x7f) ? (char)c : '.'; }
        else line += "   ";
        if (j == 7) line += ' '; // 8 バイト目の後にひと空白（x と同じ）
      }
      line += " |" + asc + "|";
      out.push_back(line);
    }
    if (truncated) out.push_back("  …(切り詰め)");
  };
  const size_t kMaxShow = 4096;
  const uint64_t size = rd64(8); // long の size は両レイアウトとも +8
  // --- long 判定: データポインタ候補（+16 既定 / +0 alternate）から size バイト読めたら採用 ---
  auto tryLong = [&](uint64_t data, const char* layout) -> bool {
    if (data < 0x1000 || size == 0 || size > (1ull << 30)) return false; // 明らかにポインタ/サイズでない
    size_t n = size < kMaxShow ? (size_t)size : kMaxShow;
    std::vector<uint8_t> buf(n, 0); size_t g2 = 0;
    if (!target_.readMemory(data, buf.data(), n, &g2) || g2 < n) return false;
    char hd[200]; snprintf(hd, sizeof(hd), "文字列 0x%llx  long(%s), len %llu, data 0x%llx",
                           (unsigned long long)addr, layout, (unsigned long long)size, (unsigned long long)data);
    emit(hd, buf.data(), n, data, size > n);
    return true;
  };
  if (tryLong(rd64(16), "既定"))       return out; // 既定: data @ +16（既定文字列は必ずここで当たる）
  if (tryLong(rd64(0),  "alternate")) return out; // alternate: data @ +0

  // --- short 判定: 既定（size=先頭>>1・文字 +1〜）／alternate（size=末尾バイト・文字 +0〜）を両様で試す ---
  auto emitShort = [&](size_t sz, uint64_t coff, const char* layout) {
    char hd[120]; snprintf(hd, sizeof(hd), "文字列 0x%llx  short(%s), len %zu", (unsigned long long)addr, layout, sz);
    emit(hd, raw + (coff - addr), sz, coff, false);
  };
  if ((raw[0] & 1) == 0 && (size_t)(raw[0] >> 1) <= 22) { emitShort(raw[0] >> 1, addr + 1, "既定"); return out; }
  if ((raw[23] & 0x80) == 0 && (size_t)(raw[23] & 0x7f) <= 23) { emitShort(raw[23] & 0x7f, addr, "alternate"); return out; }

  // --- どのレイアウトにも当てはまらない ---
  char hd[96]; snprintf(hd, sizeof(hd), "0x%llx は std::string として解釈できません（別型/未初期化/別 ABI?）", (unsigned long long)addr);
  out.push_back(hd);
  char w[120]; snprintf(w, sizeof(w), "  raw: +0=0x%llx +8=0x%llx +16=0x%llx",
                        (unsigned long long)rd64(0), (unsigned long long)rd64(8), (unsigned long long)rd64(16));
  out.push_back(w);
  return out;
}

// ===== :vec（libc++ std::vector。先頭 3 ポインタ begin/end/cap から内容を表示） =====
bool TargetSession::vectorRange(uint64_t addr, uint64_t& begin, uint64_t& end, uint64_t& cap, std::string& err) {
  uint8_t raw[24] = {0}; size_t got = 0;
  if (!target_.readMemory(addr, raw, sizeof(raw), &got) || got < sizeof(raw)) {
    err = "std::vector(24 バイト)を読めません"; return false;
  }
  auto rd64 = [&](int off) { uint64_t v = 0; for (int i = 0; i < 8; i++) v |= (uint64_t)raw[off + i] << (8 * i); return v; };
  begin = rd64(0); end = rd64(8); cap = rd64(16);
  const uint64_t kMaxBytes = 1ull << 30;
  // 妥当性: begin<=end<=cap かつ長さが常識的。
  if (!(begin <= end && end <= cap) || (end - begin) > kMaxBytes) {
    char w[176]; snprintf(w, sizeof(w), "0x%llx は std::vector として解釈できません（begin 0x%llx end 0x%llx cap 0x%llx。別型/未初期化/別 ABI?）",
                          (unsigned long long)addr, (unsigned long long)begin, (unsigned long long)end, (unsigned long long)cap);
    err = w; return false;
  }
  return true;
}

std::vector<std::string> TargetSession::cxxVector(uint64_t addr, const std::string& spec, long count,
                                                  long derefBytes, std::string& err) {
  std::vector<std::string> out;
  if (derefBytes < 0) derefBytes = 0; if (derefBytes > 4096) derefBytes = 4096;
  uint64_t begin = 0, end = 0, cap = 0;
  if (!vectorRange(addr, begin, end, cap, err)) {
    // 解釈できない場合も 3 ワードを見せる（従来どおり空は返さず説明する）。
    out.push_back(err); err.clear();
    return out;
  }
  const uint64_t byteLen = end - begin, capBytes = cap - begin;
  const size_t kMaxShow = 4096;

  // hex＋ASCII ダンプ 1 ブロック（base から data[0..n)。x のクラシックダンプと同体裁）。
  auto appendDump = [&](uint64_t base, const uint8_t* p, size_t n) {
    for (size_t off = 0; off < n; off += 16) {
      char head[24]; snprintf(head, sizeof(head), "0x%012llx  ", (unsigned long long)(base + off));
      std::string line = head, asc;
      for (int j = 0; j < 16; j++) {
        if (off + (size_t)j < n) { uint8_t c = p[off + j]; char b[4]; snprintf(b, sizeof(b), "%02x ", c);
          line += b; asc += (c >= 0x20 && c < 0x7f) ? (char)c : '.'; }
        else line += "   ";
        if (j == 7) line += ' ';
      }
      out.push_back(line + " |" + asc + "|");
    }
  };

  // --- 書式なし: [begin,end) を hex＋ASCII ダンプ（vector<uint8_t>/バイナリ向けの安全な既定） ---
  if (spec.empty()) {
    size_t n = byteLen < kMaxShow ? (size_t)byteLen : kMaxShow;
    if (count > 0 && (uint64_t)count < n) n = (size_t)count;
    char hd[200]; snprintf(hd, sizeof(hd), "vector 0x%llx  size=%llu bytes, cap=%llu bytes, data 0x%llx",
                           (unsigned long long)addr, (unsigned long long)byteLen, (unsigned long long)capBytes, (unsigned long long)begin);
    out.push_back(hd);
    if (byteLen == 0) { out.push_back("(空)"); return out; }
    std::vector<uint8_t> buf(n, 0); size_t g2 = 0;
    if (!target_.readMemory(begin, buf.data(), n, &g2) || g2 < n) { err = "データ(0x" + std::to_string(begin) + ")を読めません"; return out; }
    appendDump(begin, buf.data(), n);
    if (byteLen > n) out.push_back("  …(切り詰め)");
    return out;
  }

  // --- 書式あり: 単位(b/h/w/g)を要素サイズとして型付き列挙（件数は size から自動） ---
  char vfmt = 'x'; int vsize = 8;
  for (char c : spec) {
    if (c == 'b') vsize = 1; else if (c == 'h') vsize = 2; else if (c == 'w') vsize = 4; else if (c == 'g') vsize = 8;
    else if (c=='x'||c=='d'||c=='u'||c=='o'||c=='t'||c=='c'||c=='f'||c=='a') vfmt = c;
  }
  if (vfmt == 'c') vsize = 1;
  // スカラ整形（examine / mapWalk と同じ）。'a' は describePtr 注記。
  auto fmtVal = [this](uint64_t v, char fmt, int size) -> std::string {
    if (size < 8) v &= (size == 1 ? 0xFFULL : size == 2 ? 0xFFFFULL : 0xFFFFFFFFULL);
    char b[96];
    switch (fmt) {
      case 'd': { uint64_t sv=v; if (size<8){uint64_t sign=1ULL<<(size*8-1); if(v&sign) sv=v|~((1ULL<<(size*8))-1);} snprintf(b,sizeof(b),"%lld",(long long)sv); break; }
      case 'u': snprintf(b,sizeof(b),"%llu",(unsigned long long)v); break;
      case 'o': snprintf(b,sizeof(b),"0%llo",(unsigned long long)v); break;
      case 't': { std::string s; for (int i=size*8-1;i>=0;i--){ s+=((v>>i)&1)?'1':'0'; if(i&&i%8==0)s+=' '; } return s; }
      case 'c': { uint8_t c=(uint8_t)(v&0xFF); if (c>=0x20&&c<0x7f) snprintf(b,sizeof(b),"0x%02x '%c'",c,(char)c); else snprintf(b,sizeof(b),"0x%02x",c); break; }
      case 'a': { std::string w=describePtr(v); snprintf(b,sizeof(b),"0x%llx",(unsigned long long)v); return std::string(b)+(w.empty()?"":("  "+w)); }
      case 'f': { if (size==4){float f;uint32_t u=(uint32_t)v;memcpy(&f,&u,4);snprintf(b,sizeof(b),"%g",(double)f);} else {double d;memcpy(&d,&v,8);snprintf(b,sizeof(b),"%g",d);} break; }
      case 'x': default: snprintf(b,sizeof(b),"0x%0*llx",size*2,(unsigned long long)v); break;
    }
    return b;
  };
  const uint64_t size = byteLen / (uint64_t)vsize;
  const uint64_t capElems = capBytes / (uint64_t)vsize;
  long show = (count > 0) ? count : (long)size;
  if (show > (long)size) show = (long)size;
  const long kCapElems = 1024; if (show > kCapElems) show = kCapElems;
  char hd[224]; snprintf(hd, sizeof(hd), "vector 0x%llx  size=%llu, cap=%llu（要素 %d バイト）, data 0x%llx",
                         (unsigned long long)addr, (unsigned long long)size, (unsigned long long)capElems, vsize, (unsigned long long)begin);
  out.push_back(hd);
  if (size == 0) { out.push_back("(空)"); return out; }
  for (long i = 0; i < show; i++) {
    uint64_t ea = begin + (uint64_t)i * vsize;
    uint8_t eb[8] = {0}; size_t g2 = 0;
    if (!target_.readMemory(ea, eb, vsize, &g2) || g2 < (size_t)vsize) {
      char b[64]; snprintf(b, sizeof(b), " [%ld] 0x%llx  ??", i, (unsigned long long)ea); out.push_back(b); continue;
    }
    uint64_t v = 0; for (int b = 0; b < vsize; b++) v |= (uint64_t)eb[b] << (8 * b);
    std::string s = " [" + std::to_string(i) + "] " + fmtVal(v, vfmt, vsize);
    // 要素が 8B ポインタで derefBytes>0 なら指す先を注記（vector<char*> / vector<T*> 用）。
    if (derefBytes > 0 && vsize == 8 && v >= 0x1000) {
      std::vector<uint8_t> db((size_t)derefBytes, 0); size_t g3 = 0;
      if (target_.readMemory(v, db.data(), (size_t)derefBytes, &g3) && g3 > 0) {
        std::string asc; for (size_t j = 0; j < g3; j++) { uint8_t c = db[j]; asc += (c >= 0x20 && c < 0x7f) ? (char)c : '.'; }
        s += "  → \"" + asc + "\"";
      }
    }
    out.push_back(s);
  }
  if ((long)size > show) { char b[64]; snprintf(b, sizeof(b), "  …他 %lld 件", (long long)((long)size - show)); out.push_back(b); }
  return out;
}

// ===== :map（libc++ std::map/std::set の __tree 走査。v1 main.cpp の treeNodesLibcxx + handler を移植） =====
std::vector<std::string> TargetSession::mapWalk(uint64_t treeAddr, const std::string& spec, uint64_t valoff,
                                                long wantNodes, long derefBytes, std::string& title) {
  std::vector<std::string> out;
  if (derefBytes < 0) derefBytes = 0; if (derefBytes > 4096) derefBytes = 4096;
  auto rd = [this](uint64_t a, uint64_t& v) -> bool { return target_.readMemory(a, &v, 8); };
  // __tree を in-order に辿る（libc++ のノードは +0x00 left / +0x08 right / +0x10 parent / +0x18 color 固定）。
  auto treeNodes = [&](uint64_t ta, int maxNodes) -> std::vector<uint64_t> {
    std::vector<uint64_t> nodes;
    const uint64_t endNode = ta + 8;
    uint64_t node = 0;
    if (!rd(ta, node) || node == 0) return nodes;
    for (int i = 0; i < maxNodes && node && node != endNode; i++) {
      nodes.push_back(node);
      uint64_t r = 0;
      if (!rd(node + 8, r)) break;
      if (r) { uint64_t n = r, l = 0; int guard = 0; while (rd(n, l) && l && ++guard < 1000000) n = l; node = n; }
      else {
        uint64_t n = node; int guard = 0;
        while (++guard < 1000000) {
          uint64_t p = 0; if (!rd(n + 0x10, p) || p == 0) { n = endNode; break; }
          uint64_t pl = 0; rd(p, pl); if (pl == n) { n = p; break; } n = p;
        }
        node = n;
      }
    }
    return nodes;
  };
  // 書式は "キー書式:値書式" の 2 部構成（後方互換）。':' があれば左をキー用、右を値用に使う。
  // ':' が無ければ全体を値書式とし、キーは従来どおり node+0x20 近傍の ASCII 推定で見せる。
  std::string keySpec, valSpec = spec;
  { size_t colon = spec.find(':'); if (colon != std::string::npos) { keySpec = spec.substr(0, colon); valSpec = spec.substr(colon + 1); } }
  // 値表示の書式（examine と同じ解釈。既定 4xg）。
  int vcount = 0; char vfmt = 'x'; int vsize = 0;
  { size_t i = 0; while (i < valSpec.size() && valSpec[i]>='0' && valSpec[i]<='9') { vcount=vcount*10+(valSpec[i]-'0'); i++; }
    for (; i < valSpec.size(); i++) { char c=valSpec[i];
      if (c=='b')vsize=1; else if(c=='h')vsize=2; else if(c=='w')vsize=4; else if(c=='g')vsize=8;
      else if(c=='x'||c=='d'||c=='u'||c=='o'||c=='t'||c=='c'||c=='f'||c=='a'||c=='s')vfmt=c; }
    if (vcount<=0) vcount = (vfmt=='s')?1:4; if (vsize<=0) vsize=8; if (vfmt=='c') vsize=1; }
  // キー表示の書式（keySpec が空なら kfmt=0＝従来の ASCII 推定）。数値キー用: 既定は 8 バイト 10 進。
  char kfmt = 0; int ksize = 8;
  if (!keySpec.empty()) {
    kfmt = 'd';
    for (char c : keySpec) {
      if (c=='b')ksize=1; else if(c=='h')ksize=2; else if(c=='w')ksize=4; else if(c=='g')ksize=8;
      else if(c=='x'||c=='d'||c=='u'||c=='o'||c=='t'||c=='c'||c=='f'||c=='a'||c=='s')kfmt=c;
    }
    if (kfmt=='c') ksize=1;
  }
  // 値がコンテナなら 1 段だけインライン展開する: @v=std::vector / @s=std::string。
  char valKind = 0;
  { size_t at = valSpec.find('@'); if (at != std::string::npos && at + 1 < valSpec.size()) { char k = valSpec[at+1]; if (k=='v' || k=='s') valKind = k; } }
  // 値オフセット自動計算。node+0x20 は pair<const K,V>。V の位置は round_up(sizeof(K), alignof(V))。
  //   sizeof(K)=キー書式の単位（未指定＝文字列キーとみなし 24）, alignof(V)=コンテナは 8・スカラは単位。
  //   valoff==~0ULL は「省略」の印（呼び出し側が設定）。書式が何も無い素の :map は従来どおり 0x20。
  const int keySize = keySpec.empty() ? 24 : ksize;
  const int valAlign = (valKind=='v' || valKind=='s') ? 8 : vsize;
  bool offAuto = false; // レイアウトから実際に算出したか（素の :map の 0x20 フォールバックは除く）
  if (valoff == ~0ULL) {
    const bool haveSpec = (kfmt != 0 || valKind != 0 || !valSpec.empty());
    if (haveSpec) { valoff = 0x20 + ((uint64_t)(keySize + valAlign - 1) / (uint64_t)valAlign * (uint64_t)valAlign); offAuto = true; }
    else valoff = 0x20;
  }
  // スカラ値整形（examine と同じ）。'a' はアドレス注記（describePtr）。
  auto fmtVal = [this](uint64_t v, char fmt, int size) -> std::string {
    if (size < 8) v &= (size == 1 ? 0xFFULL : size == 2 ? 0xFFFFULL : 0xFFFFFFFFULL);
    char b[96];
    switch (fmt) {
      case 'd': { uint64_t sv=v; if (size<8){uint64_t sign=1ULL<<(size*8-1); if(v&sign) sv=v|~((1ULL<<(size*8))-1);} snprintf(b,sizeof(b),"%lld",(long long)sv); break; }
      case 'u': snprintf(b,sizeof(b),"%llu",(unsigned long long)v); break;
      case 'o': snprintf(b,sizeof(b),"0%llo",(unsigned long long)v); break;
      case 't': { std::string s; for (int i=size*8-1;i>=0;i--){ s+=((v>>i)&1)?'1':'0'; if(i&&i%8==0)s+=' '; } return s; }
      case 'c': { uint8_t c=(uint8_t)(v&0xFF); if (c>=0x20&&c<0x7f) snprintf(b,sizeof(b),"0x%02x '%c'",c,(char)c); else snprintf(b,sizeof(b),"0x%02x",c); break; }
      case 'a': { std::string w=describePtr(v); snprintf(b,sizeof(b),"0x%llx",(unsigned long long)v); return std::string(b)+(w.empty()?"":("  "+w)); }
      case 'f': { if (size==4){float f;uint32_t u=(uint32_t)v;memcpy(&f,&u,4);snprintf(b,sizeof(b),"%g",(double)f);} else {double d;memcpy(&d,&v,8);snprintf(b,sizeof(b),"%g",d);} break; }
      case 'x': default: snprintf(b,sizeof(b),"0x%0*llx",size*2,(unsigned long long)v); break;
    }
    return b;
  };

  uint64_t sz = 0; target_.readMemory(treeAddr + 0x10, &sz, 8); // __tree の size フィールド
  const int cap = 512;
  int maxN = (wantNodes >= 0) ? (int)wantNodes : ((sz > 0 && sz <= (uint64_t)cap) ? (int)sz : cap);
  if (maxN > cap) maxN = cap; if (maxN < 0) maxN = 0;
  auto nodes = treeNodes(treeAddr, maxN);
  bool mism = (wantNodes < 0 && sz > 0 && (uint64_t)nodes.size() != sz);
  char th[256];
  snprintf(th, sizeof(th), "map 0x%llx  size=%llu  走査 %zu 件  値off=0x%llx%s%s",
           (unsigned long long)treeAddr, (unsigned long long)sz, nodes.size(),
           (unsigned long long)valoff, offAuto ? "(自動)" : "",
           mism ? "  ⚠ size と不一致（別 ABI / 破損 / 上限）" : "");
  title = th;
  for (size_t i = 0; i < nodes.size(); i++) {
    uint64_t n = nodes[i];
    std::string key;
    if (kfmt == 0) {
      // 従来: node+0x20 近傍 24 バイトの最長 ASCII 連続列（libc++ std::string SSO キー想定）。
      uint8_t kb[24]; std::vector<char> kok; readMemoryTolerant(n + 0x20, kb, kok, sizeof(kb));
      std::string run;
      for (size_t j = 0; j < sizeof(kb); j++) {
        char c = kok[j] ? (char)kb[j] : 0;
        if (c >= 0x20 && c < 0x7f) { run += c; if (run.size() > key.size()) key = run; } else run.clear();
      }
      if (!key.empty()) key = "\"" + key + "\"";
    } else if (kfmt == 's') {
      // キーが C 文字列（node+0x20 がポインタでなく実体文字列のとき）。
      std::string str; uint8_t c = 0;
      for (int q = 0; q < 256; q++) { if (!target_.readMemory(n + 0x20 + q, &c, 1)) break; if (c==0) break; str += (c>=0x20 && c<0x7f) ? (char)c : '.'; }
      key = "\"" + str + "\"";
    } else {
      // 数値/スカラキー: node+0x20 から ksize バイトを keySpec の書式で整形。
      uint8_t kb[8] = {0}; std::vector<char> kok; readMemoryTolerant(n + 0x20, kb, kok, (size_t)ksize);
      bool allok = true; for (int b = 0; b < ksize; b++) if (!kok[b]) { allok = false; break; }
      if (allok) { uint64_t kv = 0; for (int b = 0; b < ksize; b++) kv |= (uint64_t)kb[b] << (8*b); key = fmtVal(kv, kfmt, ksize); }
      else key = "??";
    }
    char hd[80]; snprintf(hd, sizeof(hd), " [%zu] node 0x%llx", i, (unsigned long long)n);
    std::string head = hd; if (!key.empty()) head += "  key:" + key;
    out.push_back(head);
    { uint8_t lb[0x19]; std::vector<char> lok; readMemoryTolerant(n, lb, lok, sizeof(lb));
      auto w = [&](int off) -> std::string {
        for (int b = 0; b < 8; b++) if (!lok[off + b]) return std::string("??");
        uint64_t v = 0; for (int b = 0; b < 8; b++) v |= (uint64_t)lb[off + b] << (8 * b);
        char t[20]; snprintf(t, sizeof(t), "0x%llx", (unsigned long long)v); return t; };
      const char* col = !lok[0x18] ? "?" : (lb[0x18] ? "black" : "red");
      out.push_back("  lnk left " + w(0) + "  right " + w(8) + "  parent " + w(0x10) + "  color " + col);
    }
    uint64_t vaddr = n + valoff;
    if (valKind == 'v') {
      // 値が std::vector。begin/end/cap から要素を（要素書式で）1 段展開（上限 256 要素）。
      uint64_t vb=0, ve=0, vc=0; std::string verr;
      if (!vectorRange(vaddr, vb, ve, vc, verr)) {
        char hb[112]; snprintf(hb, sizeof(hb), "  val 0x%012llx  (vector? %s)", (unsigned long long)vaddr, verr.c_str());
        out.push_back(hb);
      } else {
        uint64_t elems = (ve - vb) / (uint64_t)vsize;
        uint64_t capel = (vc - vb) / (uint64_t)vsize;
        char hb[112]; snprintf(hb, sizeof(hb), "  vec 0x%012llx  size=%llu, cap=%llu（要素 %d バイト）",
                               (unsigned long long)vaddr, (unsigned long long)elems, (unsigned long long)capel, vsize);
        out.push_back(hb);
        const uint64_t maxInner = 256;
        uint64_t show = elems > maxInner ? maxInner : elems;
        for (uint64_t idx = 0; idx < show; idx++) {
          uint8_t eb[8]={0}; size_t g=0; std::string val;
          if (target_.readMemory(vb + idx*(uint64_t)vsize, eb, vsize, &g) && g >= (size_t)vsize) {
            uint64_t v=0; for (int b=0;b<vsize;b++) v|=(uint64_t)eb[b]<<(8*b); val = fmtVal(v, vfmt, vsize);
          } else val = "??";
          char lh[48]; snprintf(lh, sizeof(lh), "    [%llu] ", (unsigned long long)idx);
          out.push_back(std::string(lh) + val);
        }
        if (elems > show) { char e[48]; snprintf(e, sizeof(e), "    …他 %llu 件", (unsigned long long)(elems - show)); out.push_back(e); }
      }
    } else if (valKind == 's') {
      // 値が std::string。:str と同じ復号（SSO 短/ヒープ長の両対応）。
      std::string serr; auto sl = cxxString(vaddr, false, serr);
      char hb[64]; snprintf(hb, sizeof(hb), "  val 0x%012llx  std::string", (unsigned long long)vaddr);
      out.push_back(hb);
      if (!serr.empty()) out.push_back("    (" + serr + ")");
      for (auto& s : sl) out.push_back("    " + s);
    } else if (vfmt == 's') {
      std::string str; uint8_t c = 0;
      for (int q = 0; q < 256; q++) { if (!target_.readMemory(vaddr+q, &c, 1)) break; if (c==0) break; str += (c>=0x20 && c<0x7f) ? (char)c : '.'; }
      char hb[40]; snprintf(hb, sizeof(hb), "  val 0x%012llx  ", (unsigned long long)vaddr);
      out.push_back(std::string(hb) + "\"" + str + "\"");
    } else {
      size_t total = (size_t)vcount*vsize; std::vector<uint8_t> buf(total, 0); std::vector<char> vok;
      readMemoryTolerant(vaddr, buf.data(), vok, total);
      breaks().maskInto(vaddr, buf.data(), total);
      if (derefBytes > 0 && vsize == 8) {
        for (int idx = 0; idx < vcount; idx++) {
          bool allok = true; for (int bb = 0; bb < 8; bb++) if (!vok[(size_t)idx*8 + bb]) { allok = false; break; }
          uint64_t v = 0; for (int bb = 0; bb < 8; bb++) v |= (uint64_t)buf[(size_t)idx*8 + bb] << (8*bb);
          char hb[48]; snprintf(hb, sizeof(hb), "  val 0x%012llx  ", (unsigned long long)(vaddr + (size_t)idx*8));
          out.push_back(std::string(hb) + (allok ? fmtVal(v, 'x', 8) : "**************"));
          if (!allok || v == 0) continue;
          std::vector<uint8_t> db((size_t)derefBytes, 0); std::vector<char> dok;
          readMemoryTolerant(v, db.data(), dok, (size_t)derefBytes);
          breaks().maskInto(v, db.data(), (size_t)derefBytes);
          bool anyok = false; for (char cc : dok) if (cc) { anyok = true; break; }
          if (!anyok) continue;
          std::string what = describePtr(v);
          char ab[64]; snprintf(ab, sizeof(ab), "        -> 0x%llx", (unsigned long long)v);
          out.push_back(std::string(ab) + (what.empty() ? "" : ("  " + what)));
          for (long off = 0; off < derefBytes; off += 16) {
            char lh[40]; snprintf(lh, sizeof(lh), "          0x%012llx  ", (unsigned long long)(v + (uint64_t)off));
            std::string ln(lh), asc;
            for (int j = 0; j < 16 && off + j < derefBytes; j++) {
              if (dok[off + j]) { char hx[4]; snprintf(hx, sizeof(hx), "%02x ", db[off+j]); ln += hx; uint8_t cc = db[off+j]; asc += (cc>=0x20&&cc<0x7f)?(char)cc:'.'; }
              else { ln += "** "; asc += '?'; }
              if (j == 7) ln += " ";
            }
            out.push_back(ln + " |" + asc + "|");
          }
        }
      } else {
        int perLine = vsize>=8 ? 2 : vsize>=4 ? 4 : 8;
        for (int idx = 0; idx < vcount; ) {
          char hb[40]; snprintf(hb, sizeof(hb), "  val 0x%012llx  ", (unsigned long long)(vaddr + (size_t)idx*vsize));
          std::string s(hb);
          for (int j = 0; j < perLine && idx < vcount; j++, idx++) {
            bool allok = true; for (int bb = 0; bb < vsize; bb++) if (!vok[(size_t)idx*vsize + bb]) { allok = false; break; }
            if (allok) { uint64_t v = 0; for (int bb = 0; bb < vsize; bb++) v |= (uint64_t)buf[(size_t)idx*vsize + bb] << (8*bb); s += fmtVal(v, vfmt, vsize) + "  "; }
            else s += "**  ";
          }
          out.push_back(s);
        }
      }
    }
  }
  if (nodes.empty()) out.push_back("(エントリなし。空の map か tree アドレスが違います)");
  return out;
}

// ===== :fnsize（関数サイズ推定。v1 Session::estimateFuncSize を移植） =====
TargetSession::FuncExtent TargetSession::estimateFuncSize(uint64_t addr) {
  FuncExtent r;
  const Image* img = images_.byAddress(addr);
  if (!img) { r.note = "アドレスがどのイメージにも属しません（スタック/ヒープ等）"; return r; }
  r.image = img->name;

  uint64_t secEnd = 0;
  if (const Section* sec = img->sectionAt(addr)) secEnd = sec->addr + img->slide + sec->size;
  else if (img->textSize)                        secEnd = img->loadAddr + img->textSize;

  const auto& syms = symbols_.forImage(*img);
  const Symbol* anchorSym = symbols_.byAddress(*img, addr);
  uint64_t anchor = anchorSym ? anchorSym->addr : addr;
  if (!anchorSym) r.note = "先頭シンボル不明（アドレスから推定）。";

  uint64_t scanEnd = secEnd;
  if (!scanEnd || scanEnd <= anchor) scanEnd = anchor + 0x20000;
  size_t cap = (size_t)(scanEnd - anchor);
  if (cap > 0x20000) cap = 0x20000;
  std::vector<uint8_t> code(cap);
  if (!target_.readMemory(anchor, code.data(), cap)) { r.note += "コード読取に失敗しました"; return r; }
  breaks().maskInto(anchor, code.data(), cap);

  Disassembler dis(target_.arch());
  auto insns = dis.disasm(code.data(), cap, anchor, 200000);
  std::vector<std::string> mnem, ops;
  mnem.reserve(insns.size()); ops.reserve(insns.size());
  for (auto& in : insns) { mnem.push_back(in.mnemonic); ops.push_back(in.opStr); }
  const size_t n = insns.size();
  const uint64_t align = target_.arch().functionAlignment();

  std::vector<uint64_t> bounds; bounds.push_back(anchor);
  int headPro = n ? target_.arch().functionPrologueInsns(mnem.data(), ops.data(), n, 0) : 0;
  for (size_t i = (headPro ? (size_t)headPro : 1); i < n; i++) {
    if (!target_.arch().functionPrologueInsns(mnem.data(), ops.data(), n, i)) continue;
    uint64_t a = insns[i].address;
    if (align && (a % align) != 0) continue;
    if (a != bounds.back()) bounds.push_back(a);
  }

  uint64_t start = anchor, proEnd = 0;
  for (size_t i = 0; i < bounds.size(); i++) {
    if (bounds[i] <= addr) start = bounds[i];
    else { proEnd = bounds[i]; break; }
  }
  r.start = start;
  if (const Symbol* ss = symbols_.byAddress(*img, start)) if (ss->addr == start) r.name = symbols_.displayName(*ss);

  uint64_t nextSym = 0;
  for (const auto& sy : syms) if (sy.addr > start && (!nextSym || sy.addr < nextSym)) nextSym = sy.addr;

  uint64_t end = 0;
  if (nextSym) { end = nextSym; r.method = "隣接シンボル差分"; }
  if (proEnd && (!end || proEnd < end)) {
    end = proEnd;
    r.method = nextSym ? "プロローグ走査（シンボル境界より内側）" : "プロローグ走査";
  }
  if (!end) { end = (anchor + cap < scanEnd ? anchor + cap : scanEnd); r.method = "セクション終端（境界情報なし）"; }
  r.rawEnd = end;

  uint64_t trimmed = start;
  for (size_t i = 0; i < n; i++) {
    uint64_t a = insns[i].address, aend = a + insns[i].size;
    if (a < start) continue;
    if (aend > end) break;
    const std::string& m = mnem[i];
    // v2 の Disassembler は復号不能バイトで走査を止める（data 命令を出さない）ので、
    // パディング判定はニーモニックのみで行う（nop 各種 / トラップ系）。
    bool pad = m.rfind("nop", 0) == 0 ||
               m == "int3" || m == "ud2" || m == "hlt" || m == "udf" || m == "brk";
    if (!pad) trimmed = aend;
  }
  if (trimmed > start && trimmed < end) end = trimmed;

  if (start == anchor && !headPro && r.method.rfind("プロローグ", 0) == 0) {
    r.note += (r.note.empty() ? "" : " ");
    r.note += "先頭にフレーム構築が無く（leaf/FPO か）、走査が過大になっている可能性。";
  }

  r.end = end; r.size = (end > start) ? end - start : 0; r.ok = true;
  return r;
}

std::vector<std::string> TargetSession::funcSizeLines(uint64_t addr, std::string& err) {
  std::vector<std::string> out;
  FuncExtent e = estimateFuncSize(addr);
  if (!e.ok) { err = "関数サイズを推定できません: " + e.note; return out; }
  char who[96];
  if (!e.name.empty()) snprintf(who, sizeof(who), "%s!%s", e.image.c_str(), e.name.c_str());
  else                 snprintf(who, sizeof(who), "%s 0x%llx", e.image.c_str(), (unsigned long long)e.start);
  char t[192];
  snprintf(t, sizeof(t), "関数サイズ推定: %s = %llu バイト (0x%llx)",
           who, (unsigned long long)e.size, (unsigned long long)e.size);
  out.push_back(t);
  char l[160];
  snprintf(l, sizeof(l), "  範囲: 0x%llx .. 0x%llx", (unsigned long long)e.start, (unsigned long long)e.end);
  out.push_back(l);
  if (e.rawEnd > e.end) {
    uint64_t span = e.rawEnd - e.start, pad = e.rawEnd - e.end;
    char r2[160];
    snprintf(r2, sizeof(r2), "  次境界まで: %llu バイト (0x%llx)  （末尾パディング %llu バイト込み）",
             (unsigned long long)span, (unsigned long long)span, (unsigned long long)pad);
    out.push_back(r2);
  }
  out.push_back("  根拠: " + e.method);
  if (!e.note.empty()) out.push_back("  注意: " + e.note);
  return out;
}

std::vector<std::string> TargetSession::structDump(const std::string& typeName, uint64_t addr, std::string& err) {
  std::vector<std::string> out;
  const DwarfTypes* tt = nullptr;
  const DwType* root = findType(typeName, tt, addr);
  if (!root || !tt) { err = "型が見つからない: " + typeName + "（-g/dSYM 付きビルド？ :types で一覧）"; return out; }
  uint64_t sz = dwSizeOf(tt, root);
  if (sz == 0) sz = 8;
  if (sz > (1u << 16)) sz = (1u << 16); // 64KB 上限
  std::vector<uint8_t> buf((size_t)sz, 0); std::vector<char> okr;
  readMemoryTolerant(addr, buf.data(), okr, (size_t)sz);
  char th[224]; snprintf(th, sizeof(th), "型 %s @ 0x%llx （%llu バイト）",
                         dwTypeName(tt, root).c_str(), (unsigned long long)addr, (unsigned long long)sz);
  out.push_back(th);
  auto describe = [this](uint64_t v) { return describePtr(v); };
  dwEmit(out, tt, root, buf.data(), okr, 0, dwTypeName(tt, root), 0, 0, describe);
  if (out.size() == 1) out.push_back("(表示するものがありません)");
  return out;
}

} // namespace ta2
