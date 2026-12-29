#include "core/Session.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <pthread/qos.h>

#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/sysctl.h>
#include <dlfcn.h>
#include <libkern/OSByteOrder.h>
#include <mach-o/fat.h>
#include <mach/mach_vm.h>
#include <mach/message.h>
#include <mach/port.h>
#include <mach/vm_prot.h>
#include <mach/vm_statistics.h>
#include <mach-o/loader.h>
#include <mach-o/dyld_images.h>
#include <mach/task_info.h>

#include "core/Disassembler.h"

namespace ta2 {

Session::~Session() {
  detach();
}

bool Session::attach(pid_t pid, std::string& err) {
  if (!target_.attach(pid, err)) return false;
  stopState_.resize(target_.arch().threadStateCount() * sizeof(natural_t));
  if (!es_.install(target_.task(),
                   [this](thread_act_t t, exception_type_t e, const int64_t* c, int n) {
                     return onException(t, e, c, n);
                   },
                   err)) {
    target_.detach();
    return false;
  }
  images_.reload();
  startExitMonitor();
  warmSymbols(); // 全ライブラリのシンボルを裏で先読み・キャッシュ
  return true;
}

bool Session::launch(const std::string& path, char* const argv[], std::string& err) {
  if (!target_.launch(path, argv, err)) return false;
  stopState_.resize(target_.arch().threadStateCount() * sizeof(natural_t));
  if (!es_.install(target_.task(),
                   [this](thread_act_t t, exception_type_t e, const int64_t* c, int n) {
                     return onException(t, e, c, n);
                   },
                   err)) {
    target_.detach();
    return false;
  }
  startExitMonitor();
  // START_SUSPENDED の時点では dyld が走る前で、まだどのイメージも読み込まれていない
  //（PC は __dyld_start）。そのまま止めてもシンボルでブレイクできないので、メイン実行ファイルの
  // エントリ点に一時ブレイクを置いて走らせ、dyld 完了後（全シンボル解決済み）にそこで止める。
  uint64_t entry = findEntryPoint();
  if (entry) {
    addTemp(entry, false);                // 一回限り（命中／別停止のどちらでも clearTemps で自動除去）
    target_.resume();                     // START_SUSPENDED 分を解除 → entry で onException が止める
  } else {
    // エントリ不明（LC_UNIXTHREAD のみ等）: 従来どおり現在地（dyld エントリ）で停止
    images_.reload();
    auto threads = target_.threads();
    if (!threads.empty()) {
      thread_act_t t = threads[0];
      target_.getThreadState(t, stopState_.data());
      stopPc_ = target_.arch().pc(stopState_.data());
      stopThread_ = t;
      manualStop_ = true;
      lastWatchId_ = -1;
      stopExc_ = 0;
      stopped_ = true;
      queue_.push({Event::Stopped, 0});
    }
  }
  return true;
}

// メモリ領域を走査して MH_EXECUTE（メイン実行ファイル）の Mach-O ヘッダを見つけ、
// LC_MAIN の entryoff から実行時エントリ（= ヘッダ先頭 + entryoff）を返す。見つからなければ 0。
uint64_t Session::findEntryPoint() {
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

// dyld の all_image_infos.notification（イメージ増減のたびに dyld が呼ぶ関数）へ内部ソフトブレイクを置く。
// gdb/lldb と同じ手法。以降 dlopen/dlclose でそこへ #BP が来るので、メインが静かに追従できる。
// 停止中（タスク suspend 済み）に呼ぶこと。すでに設置済み、または通知アドレスが取れなければ何もしない。
void Session::ensureDyldNotifier() {
  if (dyldNotifyAddr_ && bps_.has(dyldNotifyAddr_)) return; // 設置済み
  if (!target_.isAttached()) return;
  task_dyld_info_data_t info = {};
  mach_msg_type_number_t cnt = TASK_DYLD_INFO_COUNT;
  if (task_info(target_.task(), TASK_DYLD_INFO, (task_info_t)&info, &cnt) != KERN_SUCCESS) return;
  struct dyld_all_image_infos all = {};
  size_t want = std::min(sizeof(all), (size_t)info.all_image_info_size);
  if (want < offsetof(struct dyld_all_image_infos, notification) + sizeof(void*)) return;
  if (!target_.readMemory(info.all_image_info_addr, &all, want)) return;
  uint64_t addr = (uint64_t)all.notification;
  if (!addr) return;                 // dyld が通知関数を公開していない
  if (!bps_.addSoft(addr)) return;   // ここに INT3/BRK を置く（物理層。ユーザ一覧には入れない）
  dyldNotifyAddr_ = addr;
}

// _pthread_start の実行時アドレスを解決する。新規 pthread は必ずこの関数を（新スレッド上で）
// 通ってからユーザの start_routine を呼ぶ。libsystem_pthread を直接狙い、見つからなければ全走査。
uint64_t Session::resolvePthreadStart() {
  auto tryImg = [&](const Image& im) -> uint64_t {
    auto hits = symbols_.byName(im, "_pthread_start");
    return hits.empty() ? 0 : hits[0]->addr;
  };
  if (const Image* im = images_.byName("libsystem_pthread")) {
    if (uint64_t a = tryImg(*im)) return a;
  }
  for (const auto& im : images_.images()) if (uint64_t a = tryImg(im)) return a;
  return 0;
}

// HW ブレイク/ウォッチがあるときだけ、新スレッド入口 _pthread_start に内部ソフトブレイクを置く。
// デバッグレジスタはスレッド単位なので、設定後に生成された新スレッドには自動では乗らない。この
// フックに来た時点で新スレッドはもう task_threads に現れているので、上位が HW を貼り直して即 cont できる。
void Session::ensureThreadNotifier() {
  if (!target_.isAttached()) return;
  if (!bps_.hasAnyHw()) { removeThreadNotifier(); return; } // HW が無ければ不要（ソフトはプロセス共通）
  if (threadNotifyAddr_ && bps_.has(threadNotifyAddr_)) return; // 設置済み
  uint64_t addr = resolvePthreadStart();
  if (!addr) return;                 // シンボル未解決（イメージ未整備など）。次の停止で再試行される
  if (!bps_.addSoft(addr)) return;   // INT3/BRK を置く（物理層。ユーザ一覧には入れない）
  threadNotifyAddr_ = addr;
}

void Session::removeThreadNotifier() {
  if (!threadNotifyAddr_) return;
  if (!bps_.userAt(threadNotifyAddr_)) bps_.removeSoft(threadNotifyAddr_); // ユーザ bp が同所に無ければ外す
  threadNotifyAddr_ = 0;
}

void Session::startExitMonitor() {
  monitorKq_ = kqueue();
  if (monitorKq_ < 0) return;
  struct kevent ev[2];
  // 対象 pid の終了を監視。ident=1 の EVFILT_USER は停止要求用の起こし口。
  EV_SET(&ev[0], target_.pid(), EVFILT_PROC, EV_ADD | EV_ENABLE, NOTE_EXIT, 0, nullptr);
  EV_SET(&ev[1], 1, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
  kevent(monitorKq_, ev, 2, nullptr, 0, nullptr);
  int kq = monitorKq_;
  monitor_ = std::thread([this, kq] {
    for (;;) {
      struct kevent out;
      int n = kevent(kq, nullptr, 0, &out, 1, nullptr);
      if (n <= 0) { if (n < 0 && errno == EINTR) continue; break; }
      if (out.filter == EVFILT_USER) break; // detach による停止要求
      if (out.filter == EVFILT_PROC && (out.fflags & NOTE_EXIT)) {
        queue_.push({Event::TargetExited, 0});
        break;
      }
    }
  });
}

void Session::stopExitMonitor() {
  if (monitorKq_ >= 0) {
    struct kevent trig; // 監視スレッドを起こして抜けさせる
    EV_SET(&trig, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
    kevent(monitorKq_, &trig, 1, nullptr, 0, nullptr);
  }
  if (monitor_.joinable()) monitor_.join();
  if (monitorKq_ >= 0) { close(monitorKq_); monitorKq_ = -1; }
}

const Image* Session::defaultLibImage() {
  if (!defaultLib_.empty()) { const Image* im = images_.byName(defaultLib_); if (im) return im; }
  return images_.mainExecutable();
}

std::vector<const Image*> Session::preferredImages(uint64_t contextPc) {
  std::vector<const Image*> out;
  auto add = [&](const Image* im) {
    if (!im) return;
    for (const Image* e : out) if (e == im) return; // 重複除去
    out.push_back(im);
  };
  if (!defaultLib_.empty()) add(images_.byName(defaultLib_)); // 1. uselib 明示
  if (contextPc) add(images_.byAddress(contextPc));           // 2. 実行文脈（PC のイメージ）
  add(images_.mainExecutable());                              // 3. 主実行ファイル
  return out;
}

DwarfLines* Session::linesForImage(const Image& img) {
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

bool Session::sourceLineFor(uint64_t addr, SourceLoc& out) {
  const Image* im = images_.byAddress(addr);
  if (!im) return false;
  DwarfLines* dl = linesForImage(*im);
  if (!dl) return false;
  if (!dl->lookup(addr, out)) return false;
  out.text = dl->sourceText(out.path, out.line); // 読めればソース行テキストも
  return true;
}

const DwType* Session::findType(const std::string& name, const DwarfTypes*& owner, uint64_t addrHint,
                                uint64_t contextPc) {
  owner = nullptr;
  // 探す順: preferredImages（uselib→実行文脈→主実行ファイル）→ addrHint のイメージ → 全イメージ横断。
  // 名前→アドレス（Expression）と同じ優先順にそろえ、実行中のライブラリの型を主実行ファイルより優先する。
  auto tryImg = [&](const Image* im) -> const DwType* {
    if (!im) return nullptr;
    DwarfLines* dl = linesForImage(*im);
    if (!dl) return nullptr;
    const DwType* t = dl->types().byName(name);
    if (t) { owner = &dl->types(); return t; }
    return nullptr;
  };
  for (const Image* im : preferredImages(contextPc)) if (const DwType* t = tryImg(im)) return t;
  if (addrHint) if (const DwType* t = tryImg(images_.byAddress(addrHint))) return t;
  for (const auto& im : images_.images()) if (const DwType* t = tryImg(&im)) return t;
  return nullptr;
}

std::vector<std::string> Session::typeNames(const Image* img, const std::string& filter) {
  std::vector<std::string> out;
  const Image* im = img ? img : images_.mainExecutable();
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

void Session::warmSymbols() {
  if (!warmingEnabled_.load()) return;     // バッチ等では先読みしない
  if (!target_.isAttached()) return;
  if (warmStarted_.exchange(true)) return; // 一度だけ起動
  std::vector<Image> snap = images_.images(); // 一覧をコピー（スレッド間でリストを共有しない）
  warmStop_ = false; warmDone_ = 0; warmTotal_ = (int)snap.size(); warmActive_ = true;
  queue_.push({Event::Progress, 0}); // 開始を即描画に反映
  warmer_ = std::thread([this, snap]() {
    // 低優先度で走らせ、UI を邪魔せず CPU ファンも回しすぎないようにする（省電力寄り）。
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
    auto last = std::chrono::steady_clock::now();
    for (const auto& im : snap) {
      if (warmStop_.load()) break;
      symbols_.forImage(im); // メモリ＋UUID ディスクキャッシュを温める（Symbols 側で mutex 保護）
      warmDone_.fetch_add(1);
      auto now = std::chrono::steady_clock::now();
      if (now - last > std::chrono::milliseconds(80)) { last = now; queue_.push({Event::Progress, 0}); } // 間引いて再描画
    }
    warmActive_ = false;
    queue_.push({Event::Progress, 0}); // 完了（表示から消す）
  });
}

void Session::stopSymbolWarming() {
  warmStop_ = true;
  if (warmer_.joinable()) warmer_.join();
  warmActive_ = false;
  warmStarted_ = false; // 再アタッチ時にまた先読みできるように
}

static const size_t kScTraceMax = 200; // トレース行のリングバッファ上限

bool Session::startSyscallWatch(const std::string& filter, std::string& err) {
  if (!target_.isAttached()) { err = "attach していません"; return false; }
  stopSyscallWatch(); // 二重起動を避ける（再開扱い）
  { std::lock_guard<std::mutex> lk(scMu_); scCounts_.clear(); scTrace_.clear(); scFilter_ = filter; }
  scTotal_.store(0);
  scStop_.store(false); // 観測モード

  std::string prov, name;
  DtraceCatch::parseFilter(filter, prov, name);
  if (!name.empty()) {
    // 特定の syscall/Mach トラップ: 引数・戻り値つきでトレースし、最近の呼び出しを保持する。
    // handler（consumer スレッド）は整形済み 1 行を受け取りリングバッファへ積むだけ。
    scTraceMode_.store(true);
    return dtrace_.startTrace(target_.pid(), filter, [this](const std::string& line) {
      scTotal_.fetch_add(1, std::memory_order_relaxed);
      std::lock_guard<std::mutex> lk(scMu_);
      scTrace_.push_back(line);
      if (scTrace_.size() > kScTraceMax) scTrace_.pop_front();
    }, err);
  }
  // 全件（all / mach 全件）: 名前別カウントのみ（全 syscall を引数つきで出すと洪水になるため）。
  scTraceMode_.store(false);
  return dtrace_.start(target_.pid(), filter, [this](const SyscallHit& h) {
    scTotal_.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(scMu_);
    scCounts_[h.name]++;
  }, err);
}

std::vector<std::string> Session::syscallWatchTrace() {
  std::lock_guard<std::mutex> lk(scMu_);
  return std::vector<std::string>(scTrace_.begin(), scTrace_.end());
}

bool Session::startSyscallStop(const std::string& filter, std::string& err) {
  if (!target_.isAttached()) { err = "attach していません"; return false; }
  stopSyscallWatch(); // 観測/別の停止キャッチポイントが動いていれば解除（dtrace ハンドルは 1 つ）
  { std::lock_guard<std::mutex> lk(scMu_); scCounts_.clear(); scFilter_ = filter; }
  scTotal_.store(0);
  scStop_.store(true); // 停止キャッチポイントモード
  // stopOnHit=true: D プログラムに stop() が入り、発火でカーネルが対象を凍結する。
  // handler（consumer スレッド）で通常停止へ合流させる。発火は 1 回/再開なので高頻度化しない。
  return dtrace_.start(target_.pid(), filter, [this](const SyscallHit& h) {
    scTotal_.fetch_add(1, std::memory_order_relaxed);
    onSyscallStopHit(h);
  }, err, /*stopOnHit=*/true);
}

// dtrace の stop() で既にカーネルが対象タスクを suspend 済みの状態で呼ばれる（consumer スレッド）。
void Session::onSyscallStopHit(const SyscallHit& h) {
  std::lock_guard<std::mutex> lk(m_);
  if (!target_.isAttached()) { target_.cancelExternalSuspend(); return; }
  if (stopped_.load()) {
    // 既に別理由で停止中（タスクは自分が凍結済み）。dtrace が乗せた 1 段だけ相殺して無視する。
    target_.cancelExternalSuspend();
    return;
  }
  // dtrace が掛けた suspend を自分の計上に取り込む（continue 時の resume() 1 回で解ける）。
  target_.adoptExternalSuspend();
  // ここでは暫定で先頭スレッドを採る。発火スレッドの確定（PC シンボルと捕捉名の突き合わせ）は
  // シンボル解決を伴うので、warming スレッドとの競合を避けてメインスレッド側（refineSyscallStopThread）
  // で行う。task は suspend 済みで全スレッドが凍結しているため、後から選び直しても状態は一貫する。
  auto threads = target_.threads();
  if (threads.empty()) { target_.resume(); return; } // 取り込んだ 1 段を戻して諦める
  thread_act_t t = threads[0];
  target_.getThreadState(t, stopState_.data());
  stopPc_ = target_.arch().pc(stopState_.data());
  stopThread_ = t;
  manualStop_ = true;          // 再開は Ctrl+C 停止と同じ経路（resumeManual→applyResume）
  lastWatchId_ = -1;
  stopExc_ = 0;
  stopIsSyscallCatch_ = true;
  scStopCaught_ = h.name;
  clearTemps();                // 進行中の step-over 一時ブレイクを後始末（どの停止でも外す）
  stopped_ = true;
  queue_.push({Event::Stopped, 0});
}

thread_act_t Session::firingThreadFor(const std::string& caught) {
  std::string want = caught;
  if (want.rfind("mach:", 0) == 0) want = want.substr(5); // "mach:" 前置を外す
  std::vector<uint8_t> ts(arch().threadStateCount() * sizeof(natural_t), 0);
  for (auto th : target_.threads()) {
    if (!target_.getThreadState(th, ts.data())) continue;
    uint64_t pc = arch().pc(ts.data());
    std::string fn = symbolName(pc); // 例 "write+0xa" / "_kernelrpc_mach_port_allocate_trap+0xa"
    size_t plus = fn.find('+');
    std::string base = (plus == std::string::npos) ? fn : fn.substr(0, plus);
    if (base == want) return th;
  }
  return 0;
}

void Session::refineSyscallStopThread() {
  if (!stopIsSyscallCatch_ || !stopped_.load() || !target_.isAttached()) return;
  thread_act_t t = firingThreadFor(scStopCaught_);
  if (t == 0 || t == stopThread_) return; // 見つからない／既に正しいなら暫定のまま
  stopThread_ = t;
  target_.getThreadState(t, stopState_.data());
  stopPc_ = target_.arch().pc(stopState_.data());
}

void Session::stopSyscallWatch() { dtrace_.stop(); scStop_.store(false); }

std::string Session::syscallWatchFilter() {
  std::lock_guard<std::mutex> lk(scMu_);
  return scFilter_.empty() ? std::string("all") : scFilter_;
}

std::vector<std::pair<std::string, uint64_t>> Session::syscallWatchCounts() {
  std::lock_guard<std::mutex> lk(scMu_);
  return std::vector<std::pair<std::string, uint64_t>>(scCounts_.begin(), scCounts_.end());
}

namespace {
// VM リージョンの user_tag が malloc 系（ヒープ）か。VM_MEMORY_MALLOC〜NANO の連番を広めに拾う。
bool isMallocTag(unsigned t) {
  return t >= VM_MEMORY_MALLOC && t <= VM_MEMORY_MALLOC_NANO; // 1〜11（malloc 各ゾーン/realloc 等）
}
// user_tag を日本語の用途名に。代表的なものだけ名指し、残りは "tag N"。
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
// セクション名から「区分」（人間向けの正体ラベル）を決める。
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

std::string Session::describe(uint64_t addr) {
  const Image* img = images_.byAddress(addr);
  if (!img) {
    // イメージ外（スタック/ヒープ/無名）。短いタグだけ付ける（詳しくは :what）。
    RegionInfo r;
    if (regionOf(addr, r)) {
      std::string k = (r.userTag == VM_MEMORY_STACK) ? "スタック"
                    : isMallocTag(r.userTag)         ? "ヒープ"
                    : (r.prot & VM_PROT_EXECUTE)     ? "無名コード"
                    : (r.prot & VM_PROT_WRITE)       ? "無名データ" : "無名(ro)";
      return "[" + k + "]";
    }
    return std::string();
  }
  char head[64];
  snprintf(head, sizeof(head), "%s 0x%llx", img->name.c_str(),
           (unsigned long long)(addr - img->loadAddr));
  std::string s(head);
  if (img->containsStub(addr)) { // __stubs: 直前シンボルに巻き込まれないよう、指す先を明示
    std::string t = symbols_.stubTarget(*img, addr);
    return s + (t.empty() ? "  [symbol stub]" : ("  symbol stub for: " + t));
  }
  const Symbol* sym = symbols_.byAddress(*img, addr);
  if (sym) {
    char off[32];
    snprintf(off, sizeof(off), "+0x%llx", (unsigned long long)(addr - sym->addr));
    s += "  " + symbols_.displayName(*sym) + off;
  }
  // そのアドレスにユーザのメモがあれば添える（条件3 で付けた自由記述）。
  if (const Annot* a = annots_.atExact(*img, addr))
    if (!a->memo.empty()) s += "  ; " + a->memo;
  return s;
}

// 関数サイズ推定（:fnsize）。詳細はヘッダのコメント参照。
FuncExtent Session::estimateFuncSize(uint64_t addr) {
  FuncExtent r;
  const Image* img = images_.byAddress(addr);
  if (!img) { r.note = "アドレスがどのイメージにも属しません（スタック/ヒープ等）"; return r; }
  r.image = img->name;

  // 末尾の上限＝そのコードセクション終端（無ければ __TEXT の textSize 終端）。
  uint64_t secEnd = 0;
  if (const Section* sec = img->sectionAt(addr)) secEnd = sec->vmaddr + img->slide + sec->vmsize;
  else if (img->textSize)                        secEnd = img->loadAddr + img->textSize;

  // 走査の起点（アンカー）＝直近シンボル（addr 以下で最も近い）。無ければ addr。
  // アンカーから前方へ逆アセンブルし、見つけた各プロローグ先頭を「関数境界」として並べ、
  // addr を含む区間 [containingStart, 次境界) を関数とみなす。これでシンボルが疎（stripped で
  // 関数名が無い等）でも、アンカーより先にある無名関数を正しく切り出せる。
  const auto& syms = symbols_.forImage(*img);   // addr 昇順
  const Symbol* anchorSym = symbols_.byAddress(*img, addr);
  uint64_t anchor = anchorSym ? anchorSym->addr : addr;
  if (!anchorSym) r.note = "先頭シンボル不明（アドレスから推定）。";

  // 走査範囲上限: セクション終端（無ければ 128KB 窓）。シンボル差分はこの後に別途考慮する。
  uint64_t scanEnd = secEnd;
  if (!scanEnd || scanEnd <= anchor) scanEnd = anchor + 0x20000;
  size_t cap = (size_t)(scanEnd - anchor);
  if (cap > 0x20000) cap = 0x20000;             // 安全上限 128KB
  std::vector<uint8_t> code(cap);
  if (!target_.readMemory(anchor, code.data(), cap)) { r.note += "コード読取に失敗しました"; return r; }
  bps_.maskInto(anchor, code.data(), cap);       // SW ブレイク(INT3/BRK)を元命令へ戻す（誤判定防止）

  Disassembler dis(target_.arch());
  auto insns = dis.disasm(code.data(), cap, anchor, 200000);
  std::vector<std::string> mnem, ops;
  mnem.reserve(insns.size()); ops.reserve(insns.size());
  for (auto& in : insns) { mnem.push_back(in.mnemonic); ops.push_back(in.opStr); }
  const size_t n = insns.size();
  const uint64_t align = target_.arch().functionAlignment();

  // プロローグ境界を収集（アンカー自身を境界 0 とする）。
  std::vector<uint64_t> bounds; bounds.push_back(anchor);
  int headPro = n ? target_.arch().functionPrologueInsns(mnem.data(), ops.data(), n, 0) : 0;
  for (size_t i = (headPro ? (size_t)headPro : 1); i < n; i++) {
    if (!target_.arch().functionPrologueInsns(mnem.data(), ops.data(), n, i)) continue;
    uint64_t a = insns[i].address;
    if (align && (a % align) != 0) continue;     // 関数先頭は整列しているはず（関数内の偶然一致を除外）
    if (a != bounds.back()) bounds.push_back(a);
  }

  // addr を含む区間を選ぶ: start = addr 以下で最大の境界、proEnd = その次の境界（あれば）。
  uint64_t start = anchor, proEnd = 0;
  for (size_t i = 0; i < bounds.size(); i++) {
    if (bounds[i] <= addr) start = bounds[i];
    else { proEnd = bounds[i]; break; }
  }
  r.start = start;
  // start ちょうどにシンボルがあればその名前を採る（無名関数なら空）。
  if (const Symbol* ss = symbols_.byAddress(*img, start)) if (ss->addr == start) r.name = symbols_.displayName(*ss);

  // 次シンボル（start より大きい最小アドレス）。末尾の強い上限。
  uint64_t nextSym = 0;
  for (const auto& sy : syms) if (sy.addr > start && (!nextSym || sy.addr < nextSym)) nextSym = sy.addr;

  // 末尾＝隣接シンボル差分 と プロローグ走査 の内側を採る。
  uint64_t end = 0;
  if (nextSym) { end = nextSym; r.method = "隣接シンボル差分"; }
  if (proEnd && (!end || proEnd < end)) {
    end = proEnd;
    r.method = nextSym ? "プロローグ走査（シンボル境界より内側）" : "プロローグ走査";
  }
  if (!end) { end = (anchor + cap < scanEnd ? anchor + cap : scanEnd); r.method = "セクション終端（境界情報なし）"; }
  r.rawEnd = end;

  // 末尾パディング（関数間の整列 nop/int3 等）を除外し、最後の実命令の次までに縮める。
  // x86 の多バイト nop は capstone で "nop"/"nopw"/"nopl"/"nopq" になるので前方一致で拾う。
  uint64_t trimmed = start;
  for (size_t i = 0; i < n; i++) {
    uint64_t a = insns[i].address, aend = a + insns[i].size;
    if (a < start) continue;
    if (aend > end) break;
    const std::string& m = mnem[i];
    bool pad = insns[i].data || m.rfind("nop", 0) == 0 ||
               m == "int3" || m == "ud2" || m == "hlt" || m == "udf" || m == "brk";
    if (!pad) trimmed = aend;                    // 実命令ならここまでを採用
  }
  if (trimmed > start && trimmed < end) end = trimmed; // パディング量は rawEnd との差で表現（表示側が出す）

  // FPO 警告: 先頭にフレーム構築が無い（leaf/最適化）とプロローグ走査が次関数まで伸びうる。
  if (start == anchor && !headPro && r.method.rfind("プロローグ", 0) == 0) {
    r.note += (r.note.empty() ? "" : " ");
    r.note += "先頭にフレーム構築が無く（leaf/FPO か）、走査が過大になっている可能性。";
  }

  r.end = end; r.size = (end > start) ? end - start : 0; r.ok = true;
  return r;
}

bool Session::regionOf(uint64_t addr, RegionInfo& out) {
  task_t task = target_.task();
  if (!task) return false;
  mach_vm_address_t a = addr; mach_vm_size_t sz = 0; natural_t depth = 0;
  for (int i = 0; i < 64; i++) {
    vm_region_submap_info_data_64_t info = {};
    mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;
    kern_return_t kr = mach_vm_region_recurse(task, &a, &sz, &depth, (vm_region_recurse_info_t)&info, &cnt);
    if (kr != KERN_SUCCESS) return false;
    if (info.is_submap) { depth++; continue; }      // 共有キャッシュ等のサブマップは一段潜る
    if (addr < a || addr >= a + sz) return false;    // addr は穴（未マップ）
    out.ok = true; out.base = a; out.size = sz; out.prot = info.protection;
    out.userTag = info.user_tag; out.shareMode = info.share_mode;
    return true;
  }
  return false;
}

std::vector<std::string> Session::whatIs(uint64_t addr) {
  std::vector<std::string> out;
  auto push = [&](const std::string& k, const std::string& v) { out.push_back("  " + k + ": " + v); };
  { char hdr[48]; snprintf(hdr, sizeof(hdr), "0x%llx の正体:", (unsigned long long)addr); out.push_back(hdr); }

  // コード判定: イメージの __text/実行セグメント、または実行権のある無名リージョン。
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
  // 対象メモリから C 文字列を maxLen まで読む（非印字は '.'。表示用）。
  auto readCStr = [&](uint64_t a, size_t maxLen) -> std::string {
    std::string s; char c;
    for (size_t i = 0; i < maxLen; i++) {
      if (!target_.readMemory(a + i, &c, 1) || c == 0) break;
      s += ((unsigned char)c < 0x20 && c != '\t') ? '.' : c;
    }
    return s;
  };
  // addr が文字列セクション（__cstring/__ustring）なら、その中身を返す（でなければ空）。
  auto cstrIfString = [&](uint64_t a) -> std::string {
    const Image* im = images_.byAddress(a);
    const Section* s = im ? im->sectionAt(a) : nullptr;
    if (s && (s->name == "__cstring" || s->name == "__ustring")) return readCStr(a, 72);
    return std::string();
  };

  // p が vtable らしいか（先頭から連続して関数＝__text を指すワードが続く）。count に連続数。
  // さらに p がモジュールの読み取り専用データ（__DATA_CONST/__const/__DATA）にあることを要求して
  // スタック/ヒープ上の偶然の並びを弾く（vtable は必ずイメージの const データに置かれる）。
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
  // vtable p から「クラス名」を作る。実シンボル "vtable for X" があれば X、無ければ合成名
  // CPP<16進オフセット>（オフセットはイメージ先頭からの unslid 値＝slide 非依存なので、同一クラスの
  // 別オブジェクトでも・再実行でも同じ名前になる）。イメージ外（JIT 等）は CPP@0x<絶対アドレス>。
  auto classNameForVtable = [&](uint64_t p) -> std::string {
    const Image* iv = images_.byAddress(p);
    if (iv) {
      // オブジェクトが持つ vptr は vtable シンボル先頭+0x10（Itanium ABI: offset-to-top + typeinfo
      // の 2 ワードの後ろ）を指す。シンボルはサイズを持たないので、直近下方シンボルが "vtable for X"
      // で p がその近傍（vtable 内）なら、その X を採る。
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
      // シンボルは「addr と同じセクションにあるもの」だけ出す。関数シンボルはサイズを持たないため
      // byAddress は直近下方シンボルを返し、シンボルの無い __cstring/__const 等では無関係な関数名に
      // 巻き込まれる。セクションが一致するか、シンボル先頭ちょうどのときだけ信頼して表示する。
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
      // 文字列定数なら中身も見せる。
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
    // スタックなら、どのスレッドの sp 近傍かを突き合わせる。
    auto ths = target_.threads();
    std::vector<uint8_t> stbuf(arch().threadStateCount() * sizeof(natural_t));
    for (size_t i = 0; i < ths.size(); i++) {
      if (!target_.getThreadState(ths[i], stbuf.data())) continue;
      uint64_t sp = arch().sp(stbuf.data());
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

  // 層3: ポインタ先の推定。addr 自身がコード（命令列）や文字列定数なら、値はただの命令/文字バイト
  // なので省く。それ以外（データ/定数/スタック/ヒープ）は *addr を 1 ワード読み、指す先を添える。
  if (!isCode(addr) && cstrIfString(addr).empty()) {
    uint64_t v = 0;
    if (target_.readMemory(addr, &v, sizeof(v)) && v) {
      char vb[32]; snprintf(vb, sizeof(vb), "0x%llx", (unsigned long long)v);
      std::string shown;
      std::string str = isCode(v) ? std::string() : cstrIfString(v); // 文字列を指すなら中身
      if (!str.empty())      shown = "  文字列定数 → \"" + str + "\"";   // describe の誤シンボルを避ける
      else {
        std::string dv = describe(v);
        shown = (dv.empty() ? "" : ("  " + dv)) + (isCode(v) ? "  （関数ポインタ?）" : "");
      }
      push("値(*addr)", std::string(vb) + shown);

      // C++ オブジェクト推定: 先頭ワード *addr が vtable を指していれば、この領域は C++ オブジェクト。
      // vtable のイメージ先頭オフセットで合成クラス名 CPP<offset> を付ける（RTTI/シンボルが無くても、
      // 同じクラスのオブジェクトは同じ vtable → 同じ名前になり「同一クラスだ」と識別できる）。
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
    // addr 自身が vtable（先頭数ワードが連続して関数を指す）なら、そのクラス名も出す。
    int selfVt = 0;
    if (looksLikeVtable(addr, selfVt)) {
      std::string cls = classNameForVtable(addr);
      char cb[128]; snprintf(cb, sizeof(cb), "C++ vtable（class %s・先頭 %d 個以上が関数を指す）", cls.c_str(), selfVt);
      push("推定", cb);
    }
  }
  return out;
}

std::string Session::stopReason() const {
  if (stopIsSyscallCatch_) return std::string("syscall キャッチ: ") + scStopCaught_;
  if (stopExc_ == 0) return std::string(); // 通常のブレイク/ステップ停止
  const char* name;
  switch (stopExc_) {
    case EXC_BAD_ACCESS:      name = "EXC_BAD_ACCESS（不正メモリ参照）"; break;
    case EXC_BAD_INSTRUCTION: name = "EXC_BAD_INSTRUCTION（不正命令）";  break;
    case EXC_ARITHMETIC:      name = "EXC_ARITHMETIC（算術例外）";       break;
    default:                  name = "例外";                           break;
  }
  std::string s = name;
  if (stopExc_ == EXC_BAD_ACCESS) {
    const char* kr = (stopCode0_ == KERN_INVALID_ADDRESS)   ? " KERN_INVALID_ADDRESS"
                   : (stopCode0_ == KERN_PROTECTION_FAILURE) ? " KERN_PROTECTION_FAILURE"
                   : nullptr;
    char buf[80];
    if (kr) snprintf(buf, sizeof(buf), " [%s] @0x%llx", kr + 1, (unsigned long long)(uint64_t)stopCode1_);
    else    snprintf(buf, sizeof(buf), " [code=%lld] @0x%llx", (long long)stopCode0_, (unsigned long long)(uint64_t)stopCode1_);
    s += buf;
  } else {
    char buf[48];
    snprintf(buf, sizeof(buf), " [code=%lld]", (long long)stopCode0_);
    s += buf;
  }
  return s;
}

std::string Session::symbolName(uint64_t addr) {
  const Image* img = images_.byAddress(addr);
  if (!img) return std::string();
  if (img->containsStub(addr)) {
    std::string t = symbols_.stubTarget(*img, addr);
    return t.empty() ? (img->name + " [stub]") : (t + " [stub]");
  }
  const Symbol* sym = symbols_.byAddress(*img, addr);
  if (!sym) return img->name;
  uint64_t off = addr - sym->addr;
  const std::string& dn = symbols_.displayName(*sym);
  if (off == 0) return dn;
  char buf[32];
  snprintf(buf, sizeof(buf), "+0x%llx", (unsigned long long)off);
  return dn + buf;
}

namespace {
// システムコール表。sig は引数ごとの型: d=10進, x=16進, p=ポインタ, s=C文字列(参照先), B=バッファ(長さは次の引数)。
struct Scall { int num; const char* name; const char* sig; };
const Scall kScalls[] = {
#ifdef SYS_exit
  {SYS_exit,"exit","d"},
#endif
#ifdef SYS_read
  {SYS_read,"read","dpd"},
#endif
#ifdef SYS_write
  {SYS_write,"write","dBd"},
#endif
#ifdef SYS_open
  {SYS_open,"open","sOx"},
#endif
#ifdef SYS_close
  {SYS_close,"close","d"},
#endif
#ifdef SYS_read_nocancel
  {SYS_read_nocancel,"read","dpd"},
#endif
#ifdef SYS_write_nocancel
  {SYS_write_nocancel,"write","dBd"},
#endif
#ifdef SYS_open_nocancel
  {SYS_open_nocancel,"open","sOx"},
#endif
#ifdef SYS_close_nocancel
  {SYS_close_nocancel,"close","d"},
#endif
#ifdef SYS_openat
  {SYS_openat,"openat","dsOx"},
#endif
#ifdef SYS_access
  {SYS_access,"access","sA"},
#endif
#ifdef SYS_unlink
  {SYS_unlink,"unlink","s"},
#endif
#ifdef SYS_chdir
  {SYS_chdir,"chdir","s"},
#endif
#ifdef SYS_stat64
  {SYS_stat64,"stat64","sp"},
#endif
#ifdef SYS_lstat64
  {SYS_lstat64,"lstat64","sp"},
#endif
#ifdef SYS_fstat64
  {SYS_fstat64,"fstat64","dp"},
#endif
#ifdef SYS_execve
  {SYS_execve,"execve","spp"},
#endif
#ifdef SYS_lseek
  {SYS_lseek,"lseek","ddW"},
#endif
#ifdef SYS_ioctl
  {SYS_ioctl,"ioctl","dxp"},
#endif
#ifdef SYS_fcntl
  {SYS_fcntl,"fcntl","dxx"},
#endif
#ifdef SYS_kill
  {SYS_kill,"kill","dS"},
#endif
#ifdef SYS_dup
  {SYS_dup,"dup","d"},
#endif
#ifdef SYS_dup2
  {SYS_dup2,"dup2","dd"},
#endif
#ifdef SYS_getpid
  {SYS_getpid,"getpid",""},
#endif
#ifdef SYS_mmap
  {SYS_mmap,"mmap","pdPMdx"},
#endif
#ifdef SYS_munmap
  {SYS_munmap,"munmap","pd"},
#endif
#ifdef SYS_mprotect
  {SYS_mprotect,"mprotect","pdP"},
#endif
#ifdef SYS_sysctl
  {SYS_sysctl,"sysctl","Cdpppd"},       // name(MIB), namelen, oldp, oldlenp, newp, newlen
#endif
#ifdef SYS_sysctlbyname
  {SYS_sysctlbyname,"sysctlbyname","sdpppd"}, // name(文字列,例"kern.osrelease"), namelen, oldp, oldlenp, newp, newlen
#endif
};

// 番号→名前だけの網羅表（SDK の全 SYS_*）。kScalls に無い syscall の素の名前表示に使う。
// SDK <sys/syscall.h> から自動生成（SyscallNames.inc）。sig が無いので引数は汎用（xxx）で出す。
struct ScallName { int num; const char* name; };
const ScallName kScallNames[] = {
#include "SyscallNames.inc"
};

// Mach トラップ（x86:rax のクラス=1 / arm64:x16 が負）。番号→名前と引数シグネチャ。
// sig 文字: n=ポート名, r=ポート権利, m=メッセージ型disposition, v=VMフラグ, P=VM保護,
//           d=10進, x=16進, p=ポインタ, H=mach_msgヘッダ, G=mach_msgオプション。
struct MachTrap { int num; const char* name; const char* sig; };
const MachTrap kMachTraps[] = {
  {10,"_kernelrpc_mach_vm_allocate_trap","npdv"},
  {12,"_kernelrpc_mach_vm_deallocate_trap","nxd"},
  {14,"_kernelrpc_mach_vm_protect_trap","nxddP"},
  {15,"_kernelrpc_mach_vm_map_trap","npdxvP"},
  {16,"_kernelrpc_mach_port_allocate_trap","nrp"},
  {18,"_kernelrpc_mach_port_deallocate_trap","nn"},
  {19,"_kernelrpc_mach_port_mod_refs_trap","nnrd"},
  {20,"_kernelrpc_mach_port_move_member_trap","nnn"},
  {21,"_kernelrpc_mach_port_insert_right_trap","nnnm"},
  {22,"_kernelrpc_mach_port_insert_member_trap","nnn"},
  {23,"_kernelrpc_mach_port_extract_member_trap","nnn"},
  {24,"_kernelrpc_mach_port_construct_trap","npxp"},
  {25,"_kernelrpc_mach_port_destruct_trap","nndx"},
  {26,"mach_reply_port",""}, {27,"thread_self_trap",""}, {28,"task_self_trap",""},
  {29,"host_self_trap",""},
  {31,"mach_msg_trap","HGddxdx"}, {32,"mach_msg_overwrite_trap","HGddxdxp"},
  {33,"semaphore_signal_trap","n"}, {34,"semaphore_signal_all_trap","n"},
  {35,"semaphore_signal_thread_trap","nn"}, {36,"semaphore_wait_trap","n"},
  {37,"semaphore_wait_signal_trap","nn"}, {38,"semaphore_timedwait_trap","ndd"},
  {39,"semaphore_timedwait_signal_trap","nndd"},
  {41,"_kernelrpc_mach_port_guard_trap","nnxd"}, {42,"_kernelrpc_mach_port_unguard_trap","nnx"},
  {44,"task_name_for_pid","ndp"}, {45,"task_for_pid","ndp"}, {46,"pid_for_task","np"},
  {58,"pfz_exit",""}, {59,"swtch_pri","d"}, {60,"swtch",""},
  {61,"thread_switch","nxd"}, {62,"clock_sleep_trap","nxddp"},
  {89,"mach_continuous_time_trap",""}, {90,"mach_wait_until_trap","d"},
  {91,"mk_timer_create_trap",""}, {92,"mk_timer_destroy_trap","n"},
  {93,"mk_timer_arm_trap","nd"}, {94,"mk_timer_cancel_trap","np"},
  {100,"iokit_user_client_trap","nxxxxxxx"},
};

// 名前付きフラグを "|" で連結して "A|B (0x..)" に整形するヘルパ。
struct FlagBit { uint64_t bit; const char* name; };
static std::string joinFlags(uint64_t v, const FlagBit* bits, size_t n) {
  std::string out;
  for (size_t i = 0; i < n; i++) if (v & bits[i].bit) { if (!out.empty()) out += "|"; out += bits[i].name; }
  char hx[20]; snprintf(hx, sizeof(hx), "0x%llx", (unsigned long long)v);
  if (out.empty()) return hx;
  return out + " (" + hx + ")";
}

static std::string decOpenFlags(uint64_t v) {
  const char* acc = ((v & O_ACCMODE) == O_RDONLY) ? "O_RDONLY"
                  : ((v & O_ACCMODE) == O_WRONLY) ? "O_WRONLY"
                  : ((v & O_ACCMODE) == O_RDWR)   ? "O_RDWR" : "O_?";
  static const FlagBit B[] = {
    {O_CREAT,"O_CREAT"},{O_EXCL,"O_EXCL"},{O_TRUNC,"O_TRUNC"},{O_APPEND,"O_APPEND"},
    {O_NONBLOCK,"O_NONBLOCK"},{O_CLOEXEC,"O_CLOEXEC"},{O_NOFOLLOW,"O_NOFOLLOW"},{O_DIRECTORY,"O_DIRECTORY"},
  };
  std::string out = acc;
  for (auto& b : B) if (v & b.bit) out += std::string("|") + b.name;
  char hx[20]; snprintf(hx, sizeof(hx), " (0x%llx)", (unsigned long long)v);
  return out + hx;
}
static std::string decProt(uint64_t v) {
  if (v == 0) return "PROT_NONE (0x0)";
  static const FlagBit B[] = {{PROT_READ,"PROT_READ"},{PROT_WRITE,"PROT_WRITE"},{PROT_EXEC,"PROT_EXEC"}};
  return joinFlags(v, B, 3);
}
static std::string decMapFlags(uint64_t v) {
  static const FlagBit B[] = {
    {MAP_SHARED,"MAP_SHARED"},{MAP_PRIVATE,"MAP_PRIVATE"},{MAP_FIXED,"MAP_FIXED"},{MAP_ANON,"MAP_ANON"},
  };
  return joinFlags(v, B, 4);
}
static std::string decAccess(uint64_t v) {
  if (v == F_OK) return "F_OK (0x0)";
  static const FlagBit B[] = {{R_OK,"R_OK"},{W_OK,"W_OK"},{X_OK,"X_OK"}};
  return joinFlags(v, B, 3);
}
static std::string decWhence(uint64_t v) {
  const char* s = v == SEEK_SET ? "SEEK_SET" : v == SEEK_CUR ? "SEEK_CUR" : v == SEEK_END ? "SEEK_END" : nullptr;
  if (s) return s;
  char hx[20]; snprintf(hx, sizeof(hx), "0x%llx", (unsigned long long)v); return hx;
}
static std::string decSignal(uint64_t v) {
  const char* s = (v > 0 && v < (uint64_t)NSIG) ? sys_signame[v] : nullptr;
  char buf[24];
  if (s) { snprintf(buf, sizeof(buf), "SIG%s", s); for (char* p = buf + 3; *p; p++) *p = (char)toupper((unsigned char)*p); return buf; }
  snprintf(buf, sizeof(buf), "%lld", (long long)v); return buf;
}
static std::string decMachOption(uint64_t v) {
  static const FlagBit B[] = {
    {MACH_SEND_MSG,"MACH_SEND_MSG"}, {MACH_RCV_MSG,"MACH_RCV_MSG"},
    {MACH_RCV_LARGE,"MACH_RCV_LARGE"}, {MACH_RCV_LARGE_IDENTITY,"MACH_RCV_LARGE_IDENTITY"},
    {MACH_SEND_TIMEOUT,"MACH_SEND_TIMEOUT"}, {MACH_SEND_OVERRIDE,"MACH_SEND_OVERRIDE"},
    {MACH_SEND_INTERRUPT,"MACH_SEND_INTERRUPT"}, {MACH_SEND_NOTIFY,"MACH_SEND_NOTIFY"},
    {MACH_RCV_TIMEOUT,"MACH_RCV_TIMEOUT"}, {MACH_RCV_INTERRUPT,"MACH_RCV_INTERRUPT"},
#ifdef MACH_RCV_VOUCHER
    {MACH_RCV_VOUCHER,"MACH_RCV_VOUCHER"},
#endif
#ifdef MACH_RCV_SYNC_WAIT
    {MACH_RCV_SYNC_WAIT,"MACH_RCV_SYNC_WAIT"},
#endif
#ifdef MACH_SEND_SYNC_OVERRIDE
    {MACH_SEND_SYNC_OVERRIDE,"MACH_SEND_SYNC_OVERRIDE"},
#endif
    {MACH_SEND_TRAILER,"MACH_SEND_TRAILER"},
  };
  if (v == 0) return "MACH_MSG_OPTION_NONE (0x0)";
  return joinFlags(v, B, sizeof(B) / sizeof(B[0]));
}
static std::string decPortName(uint64_t v) {
  uint32_t n = (uint32_t)v;
  if (n == 0) return "MACH_PORT_NULL";
  if (n == (uint32_t)~0u) return "MACH_PORT_DEAD";
  char b[16]; snprintf(b, sizeof(b), "0x%x", n); return b;
}
static std::string decPortRight(uint64_t v) {
  switch (v) {
    case MACH_PORT_RIGHT_SEND: return "MACH_PORT_RIGHT_SEND";
    case MACH_PORT_RIGHT_RECEIVE: return "MACH_PORT_RIGHT_RECEIVE";
    case MACH_PORT_RIGHT_SEND_ONCE: return "MACH_PORT_RIGHT_SEND_ONCE";
    case MACH_PORT_RIGHT_PORT_SET: return "MACH_PORT_RIGHT_PORT_SET";
    case MACH_PORT_RIGHT_DEAD_NAME: return "MACH_PORT_RIGHT_DEAD_NAME";
    default: { char b[24]; snprintf(b, sizeof(b), "right(%lld)", (long long)v); return b; }
  }
}
static std::string decMsgType(uint64_t v) { // disposition
  switch (v) {
    case MACH_MSG_TYPE_MOVE_RECEIVE: return "MOVE_RECEIVE";
    case MACH_MSG_TYPE_MOVE_SEND: return "MOVE_SEND";
    case MACH_MSG_TYPE_MOVE_SEND_ONCE: return "MOVE_SEND_ONCE";
    case MACH_MSG_TYPE_COPY_SEND: return "COPY_SEND";
    case MACH_MSG_TYPE_MAKE_SEND: return "MAKE_SEND";
    case MACH_MSG_TYPE_MAKE_SEND_ONCE: return "MAKE_SEND_ONCE";
    case MACH_MSG_TYPE_COPY_RECEIVE: return "COPY_RECEIVE";
    case 0: return "0";
    default: { char b[16]; snprintf(b, sizeof(b), "%lld", (long long)v); return b; }
  }
}
static std::string decVmFlags(uint64_t v) {
  static const FlagBit B[] = {
    {VM_FLAGS_ANYWHERE,"VM_FLAGS_ANYWHERE"}, {VM_FLAGS_PURGABLE,"VM_FLAGS_PURGABLE"},
    {VM_FLAGS_FIXED | 0,"" }, // placeholder（FIXED=0 は後で特別扱い）
#ifdef VM_FLAGS_OVERWRITE
    {VM_FLAGS_OVERWRITE,"VM_FLAGS_OVERWRITE"},
#endif
#ifdef VM_FLAGS_RANDOM_ADDR
    {VM_FLAGS_RANDOM_ADDR,"VM_FLAGS_RANDOM_ADDR"},
#endif
  };
  if ((v & VM_FLAGS_ANYWHERE) == 0) { // ANYWHERE 無し = FIXED
    if (v == 0) return "VM_FLAGS_FIXED (0x0)";
  }
  std::string out;
  for (auto& b : B) if (b.name[0] && (v & b.bit)) { if (!out.empty()) out += "|"; out += b.name; }
  char hx[20]; snprintf(hx, sizeof(hx), "0x%llx", (unsigned long long)v);
  return out.empty() ? std::string(hx) : out + " (" + hx + ")";
}
// mach_msg の msgh_bits を分解（remote/local の disposition と COMPLEX）。
// 現在は表示簡素化のため未使用だが、将来の詳細表示用に残す。
[[maybe_unused]] static std::string decMsghBits(uint32_t bits) {
  std::string s = "remote=" + decMsgType(MACH_MSGH_BITS_REMOTE(bits));
  uint32_t loc = MACH_MSGH_BITS_LOCAL(bits);
  if (loc) s += " local=" + decMsgType(loc);
  if (bits & MACH_MSGH_BITS_COMPLEX) s += " COMPLEX";
  return s;
}
static const char* machDescType(uint32_t t) {
  switch (t) {
    case MACH_MSG_PORT_DESCRIPTOR: return "port";
    case MACH_MSG_OOL_DESCRIPTOR: return "ool";
    case MACH_MSG_OOL_PORTS_DESCRIPTOR: return "ool_ports";
#ifdef MACH_MSG_OOL_VOLATILE_DESCRIPTOR
    case MACH_MSG_OOL_VOLATILE_DESCRIPTOR: return "ool_volatile";
#endif
#ifdef MACH_MSG_GUARDED_PORT_DESCRIPTOR
    case MACH_MSG_GUARDED_PORT_DESCRIPTOR: return "guarded_port";
#endif
    default: return "?";
  }
}

// --- MIG メッセージ ID の解釈 ---------------------------------------------
// MIG が生成するリクエストの msgh_id は「サブシステム base + ルーチン添字」。
// 添字は .defs 内の宣言順で、skip; も 1 枠消費する（nullptr で表現）。
// ここは userspace(libsyscall) ビルドの並びを XNU osfmk/mach/*.defs から採録。
// 返信は id+100。応答メッセージ（id が base+100 以上）はその旨も示す。
struct MigSubsystem { uint32_t base; const char* name; const char* const* routines; size_t count; };

static const char* const kMig_mach_host[] = { // base 200
  "host_info","host_kernel_version","host_page_size","mach_memory_object_memory_entry",
  "host_processor_info","host_get_io_master","host_get_clock_service","kmod_get_info",
  nullptr/*host_zone_info*/,"host_virtual_physical_table_info",nullptr,nullptr,nullptr,
  "processor_set_default","processor_set_create","mach_memory_object_memory_entry_64",
  "host_statistics","host_request_notification","host_lockgroup_info","host_statistics64",
  "mach_zone_info","mach_zone_force_gc","host_create_mach_voucher",
  "host_register_mach_voucher_attr_manager","host_set_atm_diagnostic_flag",
  "host_get_atm_diagnostic_flag","mach_memory_info","host_set_multiuser_config_flags",
  "host_get_multiuser_config_flags","mach_zone_info_for_zone",
};
static const char* const kMig_host_priv[] = { // base 400
  "host_get_boot_info","host_reboot","host_priv_statistics","host_default_memory_manager",
  "vm_wire","thread_wire","vm_allocate_cpm","host_processors","host_get_clock_control",
  "kmod_create","kmod_destroy","kmod_control","host_get_special_port","host_set_special_port",
  "host_set_exception_ports","host_get_exception_ports","host_swap_exception_ports",
  nullptr,"mach_vm_wire","host_processor_sets","host_processor_set_priv",nullptr,nullptr,
  "host_set_UNDServer","host_get_UNDServer","kext_request",
};
static const char* const kMig_exc[] = { // base 2401
  "exception_raise","exception_raise_state","exception_raise_state_identity",
};
static const char* const kMig_mach_exc[] = { // base 2405
  "mach_exception_raise","mach_exception_raise_state","mach_exception_raise_state_identity",
};
static const char* const kMig_mach_port[] = { // base 3200
  "mach_port_names","mach_port_type","mach_port_rename","mach_port_allocate_name",
  "mach_port_allocate","mach_port_destroy","mach_port_deallocate","mach_port_get_refs",
  "mach_port_mod_refs","mach_port_peek","mach_port_set_mscount","mach_port_get_set_status",
  "mach_port_move_member","mach_port_request_notification","mach_port_insert_right",
  "mach_port_extract_right","mach_port_set_seqno","mach_port_get_attributes",
  "mach_port_set_attributes","mach_port_allocate_qos","mach_port_allocate_full",
  "task_set_port_space","mach_port_get_srights","mach_port_space_info",
  "mach_port_dnrequest_info","mach_port_kernel_object","mach_port_insert_member",
  "mach_port_extract_member","mach_port_get_context","mach_port_set_context",
  "mach_port_kobject","mach_port_construct","mach_port_destruct","mach_port_guard",
  "mach_port_unguard","mach_port_space_basic_info","mach_port_special_reply_port_reset_link",
  "mach_port_guard_with_flags","mach_port_swap_guard","mach_port_kobject_description",
  "mach_port_is_connection_for_service","mach_port_get_service_port_info",
  "mach_port_assert_attributes",
};
static const char* const kMig_task[] = { // base 3400
  "task_create","task_terminate","task_threads","mach_ports_register","mach_ports_lookup",
  "task_info","task_set_info","task_suspend","task_resume","task_get_special_port",
  "task_set_special_port","thread_create","thread_create_running","task_set_exception_ports",
  "task_get_exception_ports","task_swap_exception_ports","lock_set_create","lock_set_destroy",
  "semaphore_create","semaphore_destroy","task_policy_set","task_policy_get","task_sample",
  "task_policy","task_set_emulation","task_get_emulation_vector","task_set_emulation_vector",
  "task_set_ras_pc","task_zone_info","task_assign","task_assign_default","task_get_assignment",
  "task_set_policy","task_get_state","task_set_state","task_set_phys_footprint_limit",
  "task_suspend2","task_resume2","task_purgable_info","task_get_mach_voucher",
  "task_set_mach_voucher","task_swap_mach_voucher","task_generate_corpse","task_map_corpse_info",
  "task_register_dyld_image_infos","task_unregister_dyld_image_infos","task_get_dyld_image_infos",
  "task_register_dyld_shared_cache_image_info","task_register_dyld_set_dyld_state",
  "task_register_dyld_get_process_state","task_map_corpse_info_64","task_inspect",
  "task_get_exc_guard_behavior","task_set_exc_guard_behavior",nullptr,"mach_task_is_self",
  "task_dyld_process_info_notify_register","task_create_identity_token",
  "task_identity_token_get_task_port","task_dyld_process_info_notify_deregister",
  "task_get_exception_ports_info",
};
static const char* const kMig_thread_act[] = { // base 3600
  "thread_terminate","act_get_state","act_set_state","thread_get_state","thread_set_state",
  "thread_suspend","thread_resume","thread_abort","thread_abort_safely","thread_depress_abort",
  "thread_get_special_port","thread_set_special_port","thread_info","thread_set_exception_ports",
  "thread_get_exception_ports","thread_swap_exception_ports","thread_policy","thread_policy_set",
  "thread_policy_get","thread_sample","etap_trace_thread","thread_assign","thread_assign_default",
  "thread_get_assignment","thread_set_policy","thread_get_mach_voucher","thread_set_mach_voucher",
  "thread_swap_mach_voucher","thread_convert_thread_state",
};
static const char* const kMig_vm_map[] = { // base 3800
  "vm_region","vm_allocate","vm_deallocate","vm_protect","vm_inherit","vm_read","vm_read_list",
  "vm_write","vm_copy","vm_read_overwrite","vm_msync","vm_behavior_set","vm_map",
  "vm_machine_attribute","vm_remap","task_wire","mach_make_memory_entry","vm_map_page_query",
  "mach_vm_region_info","vm_mapped_pages_info",nullptr,"vm_region_recurse","vm_region_recurse_64",
  "mach_vm_region_info_64","vm_region_64","mach_make_memory_entry_64","vm_map_64",
};
static const char* const kMig_mach_vm[] = { // base 4800
  "mach_vm_allocate","mach_vm_deallocate","mach_vm_protect","mach_vm_inherit","mach_vm_read",
  "mach_vm_read_list","mach_vm_write","mach_vm_copy","mach_vm_read_overwrite","mach_vm_msync",
  "mach_vm_behavior_set","mach_vm_map","mach_vm_machine_attribute","mach_vm_remap",
  "mach_vm_page_query","mach_vm_region_recurse","mach_vm_region","mach_make_memory_entry",
  "mach_vm_purgable_control","mach_vm_page_info","mach_vm_page_range_query","mach_vm_remap_new",
};

static const MigSubsystem kMigSubsystems[] = {
  {200,  "mach_host",  kMig_mach_host,  sizeof(kMig_mach_host)/sizeof(char*)},
  {400,  "host_priv",  kMig_host_priv,  sizeof(kMig_host_priv)/sizeof(char*)},
  {2401, "exc",        kMig_exc,        sizeof(kMig_exc)/sizeof(char*)},
  {2405, "mach_exc",   kMig_mach_exc,   sizeof(kMig_mach_exc)/sizeof(char*)},
  {3200, "mach_port",  kMig_mach_port,  sizeof(kMig_mach_port)/sizeof(char*)},
  {3400, "task",       kMig_task,       sizeof(kMig_task)/sizeof(char*)},
  {3600, "thread_act", kMig_thread_act, sizeof(kMig_thread_act)/sizeof(char*)},
  {3800, "vm_map",     kMig_vm_map,     sizeof(kMig_vm_map)/sizeof(char*)},
  {4800, "mach_vm",    kMig_mach_vm,    sizeof(kMig_mach_vm)/sizeof(char*)},
};

// msgh_id を "task_info" のようなルーチン名へ。返信(id>=base+100)は "…(reply)"。
// 該当サブシステムの枠外/skip 枠なら "subsys+N" に、どのサブシステムにも入らなければ空文字。
static std::string migMsgName(uint32_t id) {
  uint32_t req = id;
  bool reply = false;
  for (const auto& s : kMigSubsystems) {        // 応答は要求 id+100
    if (id >= s.base + 100 && id < s.base + 100 + s.count) { req = id - 100; reply = true; break; }
  }
  for (const auto& s : kMigSubsystems) {
    if (req >= s.base && req < s.base + s.count) {
      const char* nm = s.routines[req - s.base];
      std::string out;
      if (nm) out = nm;
      else    out = std::string(s.name) + "+" + std::to_string(req - s.base);
      if (reply) out += " (reply)";
      return out;
    }
  }
  return "";
}

// sysctl(2) の MIB（name 配列 int[namelen]）を "kern.osrelease" のようなドット名へ訳す。
// 主要 OID を名前化し、代表的なものには日本語の意味も添える（例: カーネルバージョン取得）。
// 未知の節は数値のまま。arch 非依存（単なる int 配列の解釈）。
std::string sysctlMibName(const int32_t* mib, unsigned len) {
  if (len == 0) return "{}";
  auto top = [](int v) -> const char* {
    switch (v) {
#ifdef CTL_KERN
      case CTL_KERN: return "kern";
#endif
#ifdef CTL_VM
      case CTL_VM: return "vm";
#endif
#ifdef CTL_VFS
      case CTL_VFS: return "vfs";
#endif
#ifdef CTL_NET
      case CTL_NET: return "net";
#endif
#ifdef CTL_DEBUG
      case CTL_DEBUG: return "debug";
#endif
#ifdef CTL_HW
      case CTL_HW: return "hw";
#endif
#ifdef CTL_MACHDEP
      case CTL_MACHDEP: return "machdep";
#endif
#ifdef CTL_USER
      case CTL_USER: return "user";
#endif
      default: return nullptr;
    }
  };
  auto kern2 = [](int v) -> const char* {
    switch (v) {
#ifdef KERN_OSTYPE
      case KERN_OSTYPE: return "ostype";
#endif
#ifdef KERN_OSRELEASE
      case KERN_OSRELEASE: return "osrelease";
#endif
#ifdef KERN_OSREV
      case KERN_OSREV: return "osrevision";
#endif
#ifdef KERN_VERSION
      case KERN_VERSION: return "version";
#endif
#ifdef KERN_MAXVNODES
      case KERN_MAXVNODES: return "maxvnodes";
#endif
#ifdef KERN_MAXPROC
      case KERN_MAXPROC: return "maxproc";
#endif
#ifdef KERN_MAXFILES
      case KERN_MAXFILES: return "maxfiles";
#endif
#ifdef KERN_ARGMAX
      case KERN_ARGMAX: return "argmax";
#endif
#ifdef KERN_HOSTNAME
      case KERN_HOSTNAME: return "hostname";
#endif
#ifdef KERN_HOSTID
      case KERN_HOSTID: return "hostid";
#endif
#ifdef KERN_CLOCKRATE
      case KERN_CLOCKRATE: return "clockrate";
#endif
#ifdef KERN_PROC
      case KERN_PROC: return "proc";
#endif
#ifdef KERN_NGROUPS
      case KERN_NGROUPS: return "ngroups";
#endif
#ifdef KERN_BOOTTIME
      case KERN_BOOTTIME: return "boottime";
#endif
#ifdef KERN_OSRELDATE
      case KERN_OSRELDATE: return "osreldate";
#endif
#ifdef KERN_BOOTFILE
      case KERN_BOOTFILE: return "bootfile";
#endif
#ifdef KERN_MAXFILESPERPROC
      case KERN_MAXFILESPERPROC: return "maxfilesperproc";
#endif
#ifdef KERN_MAXPROCPERUID
      case KERN_MAXPROCPERUID: return "maxprocperuid";
#endif
#ifdef KERN_PROCARGS
      case KERN_PROCARGS: return "procargs";
#endif
#ifdef KERN_PROCARGS2
      case KERN_PROCARGS2: return "procargs2";
#endif
#ifdef KERN_OSVERSION
      case KERN_OSVERSION: return "osversion";
#endif
#ifdef KERN_USRSTACK32
      case KERN_USRSTACK32: return "usrstack32";
#endif
#ifdef KERN_USRSTACK64
      case KERN_USRSTACK64: return "usrstack64";
#endif
#ifdef KERN_PROCNAME
      case KERN_PROCNAME: return "procname";
#endif
#ifdef KERN_THREADNAME
      case KERN_THREADNAME: return "threadname";
#endif
      default: return nullptr;
    }
  };
  auto hw2 = [](int v) -> const char* {
    switch (v) {
#ifdef HW_MACHINE
      case HW_MACHINE: return "machine";
#endif
#ifdef HW_MODEL
      case HW_MODEL: return "model";
#endif
#ifdef HW_NCPU
      case HW_NCPU: return "ncpu";
#endif
#ifdef HW_BYTEORDER
      case HW_BYTEORDER: return "byteorder";
#endif
#ifdef HW_PHYSMEM
      case HW_PHYSMEM: return "physmem";
#endif
#ifdef HW_USERMEM
      case HW_USERMEM: return "usermem";
#endif
#ifdef HW_PAGESIZE
      case HW_PAGESIZE: return "pagesize";
#endif
#ifdef HW_MACHINE_ARCH
      case HW_MACHINE_ARCH: return "machinearch";
#endif
#ifdef HW_CPU_FREQ
      case HW_CPU_FREQ: return "cpufrequency";
#endif
#ifdef HW_BUS_FREQ
      case HW_BUS_FREQ: return "busfrequency";
#endif
#ifdef HW_CACHELINE
      case HW_CACHELINE: return "cachelinesize";
#endif
#ifdef HW_L1ICACHESIZE
      case HW_L1ICACHESIZE: return "l1icachesize";
#endif
#ifdef HW_L1DCACHESIZE
      case HW_L1DCACHESIZE: return "l1dcachesize";
#endif
#ifdef HW_L2CACHESIZE
      case HW_L2CACHESIZE: return "l2cachesize";
#endif
#ifdef HW_L3CACHESIZE
      case HW_L3CACHESIZE: return "l3cachesize";
#endif
#ifdef HW_TB_FREQ
      case HW_TB_FREQ: return "tbfrequency";
#endif
#ifdef HW_MEMSIZE
      case HW_MEMSIZE: return "memsize";
#endif
#ifdef HW_AVAILCPU
      case HW_AVAILCPU: return "availcpu";
#endif
      default: return nullptr;
    }
  };

  // kern.proc.<種別> の第3階層（KERN_PROC_*）。後続はその種別の引数（PID/UID 等）。
  auto proc3 = [](int v) -> const char* {
    switch (v) {
#ifdef KERN_PROC_ALL
      case KERN_PROC_ALL: return "all";
#endif
#ifdef KERN_PROC_PID
      case KERN_PROC_PID: return "pid";
#endif
#ifdef KERN_PROC_PGRP
      case KERN_PROC_PGRP: return "pgrp";
#endif
#ifdef KERN_PROC_SESSION
      case KERN_PROC_SESSION: return "session";
#endif
#ifdef KERN_PROC_TTY
      case KERN_PROC_TTY: return "tty";
#endif
#ifdef KERN_PROC_UID
      case KERN_PROC_UID: return "uid";
#endif
#ifdef KERN_PROC_RUID
      case KERN_PROC_RUID: return "ruid";
#endif
#ifdef KERN_PROC_LCID
      case KERN_PROC_LCID: return "lcid";
#endif
      default: return nullptr;
    }
  };

  const char* t0 = top(mib[0]);
  std::string dotted;
  if (t0) dotted = t0; else dotted = std::to_string(mib[0]);
  bool kernProc = false;
#if defined(CTL_KERN) && defined(KERN_PROC)
  kernProc = (len >= 2 && mib[0] == CTL_KERN && mib[1] == KERN_PROC);
#endif
  for (unsigned i = 1; i < len; i++) {
    const char* nm = nullptr;
    if (i == 1) {
#ifdef CTL_KERN
      if (mib[0] == CTL_KERN) nm = kern2(mib[1]);
#endif
#ifdef CTL_HW
      if (mib[0] == CTL_HW) nm = hw2(mib[1]);
#endif
    } else if (i == 2 && kernProc) {
      nm = proc3(mib[2]); // kern.proc.<種別>
    }
    dotted += ".";
    if (nm) dotted += nm; else dotted += std::to_string(mib[i]);
  }

  // 代表的な取得対象には意味を併記（何を読もうとしているか分かるように）。
  const char* meaning = nullptr;
#if defined(CTL_KERN) && defined(KERN_OSRELEASE)
  if (len == 2 && mib[0] == CTL_KERN && mib[1] == KERN_OSRELEASE) meaning = "カーネルのリリース番号（Darwin バージョン）";
#endif
#if defined(CTL_KERN) && defined(KERN_OSTYPE)
  if (len == 2 && mib[0] == CTL_KERN && mib[1] == KERN_OSTYPE) meaning = "OS 種別（\"Darwin\"）";
#endif
#if defined(CTL_KERN) && defined(KERN_VERSION)
  if (len == 2 && mib[0] == CTL_KERN && mib[1] == KERN_VERSION) meaning = "カーネルのビルド文字列";
#endif
#if defined(CTL_KERN) && defined(KERN_OSVERSION)
  if (len == 2 && mib[0] == CTL_KERN && mib[1] == KERN_OSVERSION) meaning = "OS ビルド番号";
#endif
#if defined(CTL_KERN) && defined(KERN_OSREV)
  if (len == 2 && mib[0] == CTL_KERN && mib[1] == KERN_OSREV) meaning = "OS リビジョン";
#endif
#if defined(CTL_KERN) && defined(KERN_HOSTNAME)
  if (len == 2 && mib[0] == CTL_KERN && mib[1] == KERN_HOSTNAME) meaning = "ホスト名";
#endif
#if defined(CTL_KERN) && defined(KERN_BOOTTIME)
  if (len == 2 && mib[0] == CTL_KERN && mib[1] == KERN_BOOTTIME) meaning = "起動時刻";
#endif
#if defined(CTL_HW) && defined(HW_NCPU)
  if (len == 2 && mib[0] == CTL_HW && mib[1] == HW_NCPU) meaning = "CPU 数";
#endif
#if defined(CTL_HW) && defined(HW_MEMSIZE)
  if (len == 2 && mib[0] == CTL_HW && mib[1] == HW_MEMSIZE) meaning = "物理メモリ量（バイト）";
#endif
#if defined(CTL_HW) && defined(HW_MODEL)
  if (len == 2 && mib[0] == CTL_HW && mib[1] == HW_MODEL) meaning = "機種名";
#endif
#if defined(CTL_HW) && defined(HW_MACHINE)
  if (len == 2 && mib[0] == CTL_HW && mib[1] == HW_MACHINE) meaning = "CPU アーキテクチャ";
#endif

  // kern.proc.* はプロセス情報照会。種別と引数から意味を動的に組み立てる。
  std::string meaningStr;
#if defined(CTL_KERN) && defined(KERN_PROC)
  if (kernProc && len >= 3) {
    int sel = mib[2];
    long long val = (len >= 4) ? (long long)mib[3] : -1;
#ifdef KERN_PROC_PID
    if (sel == KERN_PROC_PID)
      meaningStr = "PID " + (len >= 4 ? std::to_string(val) : std::string("?")) +
                   " のプロセス情報（kinfo_proc）。P_TRACED 検査＝アンチデバッグの定石に多い";
    else
#endif
#ifdef KERN_PROC_ALL
    if (sel == KERN_PROC_ALL) meaningStr = "全プロセス一覧（kinfo_proc 配列）";
    else
#endif
#ifdef KERN_PROC_UID
    if (sel == KERN_PROC_UID) meaningStr = (len >= 4 ? "UID " + std::to_string(val) : std::string("UID 指定")) + " のプロセス一覧";
    else
#endif
#ifdef KERN_PROC_RUID
    if (sel == KERN_PROC_RUID) meaningStr = (len >= 4 ? "実 UID " + std::to_string(val) : std::string("実 UID 指定")) + " のプロセス一覧";
    else
#endif
#ifdef KERN_PROC_PGRP
    if (sel == KERN_PROC_PGRP) meaningStr = (len >= 4 ? "プロセスグループ " + std::to_string(val) : std::string("プロセスグループ指定")) + " の一覧";
    else
#endif
      meaningStr = "プロセス情報照会";
  }
#endif

  std::string out = "\"" + dotted + "\"";
  if (meaning) { out += " ("; out += meaning; out += ")"; }
  else if (!meaningStr.empty()) { out += " ("; out += meaningStr; out += ")"; }
  return out;
}
} // namespace

std::string Session::syscallAtStop() {
  if (!stopped_.load()) return std::string();
  Arch& a = target_.arch();

  // 停止位置の命令が syscall/svc か（ブレイク命令バイトは元に戻して判定）
  uint8_t code[16] = {}; size_t got = 0;
  if (!target_.readMemory(stopPc_, code, sizeof(code), &got) || got == 0) return std::string();
  bps_.maskInto(stopPc_, code, got);
  Disassembler dis(a);
  auto insns = dis.disasm(code, got, stopPc_, 1);
  if (insns.empty() || insns[0].kind != InsnKind::Syscall) return std::string();

  uint64_t raw = a.syscallNumberReg(stopState_.data());
  // クラス判定: x86 は rax 上位バイト（Mach=1, Unix=2）。arm64 は x16 が負なら Mach トラップ。
  int cls = (int)((raw >> 24) & 0xff);
  bool mach; uint64_t num;
  if (cls == 2)                   { mach = false; num = raw & 0xffffff; } // x86 Unix
  else if (cls == 1)              { mach = true;  num = raw & 0xffffff; } // x86 Mach
  else if ((int64_t)raw < 0)      { mach = true;  num = (uint64_t)(-(int64_t)raw); } // arm64 Mach
  else                            { mach = false; num = raw & 0xffffff; } // arm64 Unix

  // 参照先ヘルパ
  auto cstr = [&](uint64_t p) -> std::string {
    if (!p) return "NULL";
    char buf[128] = {}; size_t n = 0;
    if (!target_.readMemory(p, buf, sizeof(buf) - 1, &n) && n == 0) return "";
    std::string out = "\"";
    for (size_t i = 0; i < sizeof(buf) - 1 && buf[i]; i++) {
      unsigned char c = (unsigned char)buf[i];
      if (c == '\n') out += "\\n"; else if (c == '\t') out += "\\t";
      else if (isprint(c)) out += (char)c; else { char h[5]; snprintf(h, sizeof(h), "\\x%02x", c); out += h; }
      if (out.size() > 80) { out += "…"; break; }
    }
    return out + "\"";
  };
  auto buffer = [&](uint64_t p, uint64_t len) -> std::string {
    if (!p) return "NULL";
    size_t want = (size_t)(len < 48 ? len : 48);
    std::vector<uint8_t> b(want ? want : 1); size_t n = 0;
    target_.readMemory(p, b.data(), want, &n);
    std::string out = "\"";
    for (size_t i = 0; i < n; i++) {
      unsigned char c = b[i];
      if (c == '\n') out += "\\n"; else if (c == '\t') out += "\\t";
      else if (isprint(c)) out += (char)c; else { char h[5]; snprintf(h, sizeof(h), "\\x%02x", c); out += h; }
    }
    out += "\"";
    if (len > want) out += "…";
    return out;
  };
  // sysctl(2) の name 配列（int[namelen]）を読み、ドット名へ訳す（例 "kern.osrelease"）。
  auto sysctlMib = [&](uint64_t p, uint64_t namelen) -> std::string {
    char hx[24]; snprintf(hx, sizeof(hx), "0x%llx ", (unsigned long long)p);
    if (!p || namelen == 0) return std::string(hx) + "{}";
    unsigned n = (unsigned)(namelen > 16 ? 16 : namelen); // CTL_MAXNAME は 12。安全上限 16。
    int32_t mib[16] = {};
    if (!target_.readMemory(p, mib, n * sizeof(int32_t))) return std::string(hx);
    return std::string(hx) + sysctlMibName(mib, n);
  };
  // mach_msg_header_t を読む: msgh_bits 分解・id・ポート、COMPLEX ならディスクリプタも解析。
  // 注意: これはあくまで $rdi 構造体の中身。実際の転送サイズは引数 send_size/rcv_size の方であり、
  // 構造体の msgh_size は送信長としてはカーネルに使われない（カーネルは引数でコピー長を決め、
  // msgh_size は send_size で上書きする）。そのため msgh_size= と明示し、受信（SEND ビット無し）の
  // ときは構造体が呼び出し前＝未初期化なので中身を解釈しない（丸ごとゴミになるのを防ぐ）。
  auto machHeader = [&](uint64_t p) -> std::string {
    char hx[24]; snprintf(hx, sizeof(hx), "0x%llx", (unsigned long long)p);
    if (!p) return "NULL";
    std::string ptr = hx;                                 // バッファポインタ＋推定解釈（$rbp±/sym 等）
    { std::string ip = describePtr(p); if (!ip.empty()) ptr += " (" + ip + ")"; }
    uint64_t opt = a.syscallArgReg(stopState_.data(), 1); // mach_msg*_trap の option は arg1
    if (!(opt & MACH_SEND_MSG))                            // 純粋受信: このバッファは復路で充填される
      return ptr + " (受信バッファ: 返り時に充填)";
    uint32_t h[6] = {}; // bits,size,remote,local,voucher,id
    if (!target_.readMemory(p, h, sizeof(h))) return ptr;
    // msgh_id を MIG ルーチン名へ（例 id=3603=thread_get_state）。
    std::string idstr = std::to_string((int)h[5]);
    std::string rtn = migMsgName(h[5]);
    if (!rtn.empty()) idstr += "=" + rtn;

    // thread/act/task の get_state/set_state は本体先頭(NDR 8B の次)に flavor がある。
    // 単純メッセージ(非 COMPLEX)なので flavor は header(24)+NDR(8)=offset 32 の int。
    // flavor を x86_DEBUG_STATE64 等の名前へ解決（arch 依存）。
    std::string flavorStr; // 先頭スペース込み " flavor=..."（無ければ空）
    if (!(h[0] & MACH_MSGH_BITS_COMPLEX) &&
        (rtn.size() >= 10 &&
         (rtn.compare(rtn.size()-10, 10, "_get_state") == 0 ||
          rtn.compare(rtn.size()-10, 10, "_set_state") == 0))) {
      uint32_t flavor = 0;
      if (target_.readMemory(p + 32, &flavor, 4)) {
        const char* fn = a.threadStateFlavorName(flavor);
        char fb[64];
        if (fn) snprintf(fb, sizeof(fb), " flavor=%s", fn);
        else    snprintf(fb, sizeof(fb), " flavor=%u", flavor);
        flavorStr = fb;
      }
    }
    // 行が長く末尾の flavor が画面外に切れるため、msgh_size・ポート(rport/lport)・
    // disposition(remote/local) は省略し、id と flavor だけを簡潔に出す。
    std::string out = ptr + " {id=" + idstr + flavorStr + "}";

    // COMPLEX: ヘッダ(24B)直後の body(descriptor_count) とディスクリプタ列を解析（64bit ユーザ ABI）。
    if (h[0] & MACH_MSGH_BITS_COMPLEX) {
      uint32_t dcount = 0;
      if (target_.readMemory(p + 24, &dcount, 4) && dcount && dcount < 256) {
        out += "  descriptors=" + std::to_string(dcount) + " [";
        uint64_t d = p + 28; // body の直後
        for (uint32_t i = 0; i < dcount && i < 8; i++) {
          uint8_t raw[16] = {};
          if (!target_.readMemory(d, raw, sizeof(raw))) break;
          uint32_t w8; memcpy(&w8, raw + 8, 4);         // offset 8 の 32bit（type は最上位バイト）
          uint32_t type = (w8 >> 24) & 0xff;
          if (i) out += ", ";
          out += machDescType(type);
          if (type == MACH_MSG_PORT_DESCRIPTOR) {        // 12B: name(0), …, disp(byte10), type(byte11)
            uint32_t name; memcpy(&name, raw, 4);
            uint32_t disp = (w8 >> 16) & 0xff;
            out += "(" + decPortName(name) + "," + decMsgType(disp) + ")";
            d += 12;
          } else if (type == MACH_MSG_OOL_DESCRIPTOR) {  // 16B: addr(0..8), type@8, size@12
            uint32_t sz; memcpy(&sz, raw + 12, 4);
            out += "(size=" + std::to_string(sz) + ")";
            d += 16;
          } else if (type == MACH_MSG_OOL_PORTS_DESCRIPTOR) { // 16B: addr, disp@byte10, type@11, count@12
            uint32_t cnt; memcpy(&cnt, raw + 12, 4);
            uint32_t disp = (w8 >> 16) & 0xff;
            out += "(" + decMsgType(disp) + ",count=" + std::to_string(cnt) + ")";
            d += 16;
          } else { d += 16; } // 未知は 16B 進めて継続（best-effort）
        }
        if (dcount > 8) out += ", …";
        out += "]";
      }
    }
    return out;
  };

  // シグネチャ 1 文字に従って引数 i を整形（Mach/BSD 共通）
  auto fmtArg = [&](const char* sig, int i) -> std::string {
    uint64_t v = a.syscallArgReg(stopState_.data(), i);
    char hex[24];
    switch (sig[i]) {
      case 'd': return std::to_string((long long)(int64_t)v);
      case 's': snprintf(hex, sizeof(hex), "0x%llx ", (unsigned long long)v); return std::string(hex) + cstr(v);
      case 'B': { uint64_t len = a.syscallArgReg(stopState_.data(), i + 1);
                  snprintf(hex, sizeof(hex), "0x%llx ", (unsigned long long)v); return std::string(hex) + buffer(v, len); }
      case 'C': { uint64_t namelen = a.syscallArgReg(stopState_.data(), i + 1);
                  return sysctlMib(v, namelen); }        // sysctl の MIB（name 配列）
      case 'O': return decOpenFlags(v);
      case 'P': return decProt(v);
      case 'M': return decMapFlags(v);
      case 'A': return decAccess(v);
      case 'W': return decWhence(v);
      case 'S': return decSignal(v);
      case 'G': return decMachOption(v);          // mach_msg オプション
      case 'H': return machHeader(v);             // mach_msg_header_t*
      case 'n': return decPortName(v);            // Mach ポート名
      case 'r': return decPortRight(v);           // Mach ポート権利
      case 'm': return decMsgType(v);             // メッセージ型 disposition
      case 'v': return decVmFlags(v);             // VM フラグ
      case 'p': { snprintf(hex, sizeof(hex), "0x%llx", (unsigned long long)v); // ポインタ: 推定解釈を併記
                  std::string ip = describePtr(v); return std::string(hex) + (ip.empty() ? "" : " (" + ip + ")"); }
      default:  snprintf(hex, sizeof(hex), "0x%llx", (unsigned long long)v); return hex; // x（ポート/フラグ等は生）
    }
  };
  auto formatArgs = [&](const char* sig) -> std::string {
    std::string args; int n = (int)strlen(sig);
    for (int i = 0; i < n && i < 6; i++) { if (i) args += ", "; args += fmtArg(sig, i); }
    return args;
  };

  if (mach) { // Mach トラップ
    const MachTrap* mt = nullptr;
    for (const auto& m : kMachTraps) if ((uint64_t)m.num == num) { mt = &m; break; }
    if (mt) return std::string(mt->name) + "(" + formatArgs(mt->sig) + ")";
    return "mach_trap#" + std::to_string((long long)num) + "(" + formatArgs("xxx") + ")";
  }

  const Scall* info = nullptr;
  for (const auto& s : kScalls) if ((uint64_t)s.num == num) { info = &s; break; }
  std::string name;
  if (info) name = info->name;
  else {
    // 引数デコード表(kScalls)に無い syscall は、網羅表から名前だけ引く（例 sysctl）。
    for (const auto& s : kScallNames) if ((uint64_t)s.num == num) { name = s.name; break; }
    if (name.empty()) name = std::string("syscall#") + std::to_string((long long)num);
  }
  return name + "(" + formatArgs(info ? info->sig : "xxx") + ")";
}

// 文字列を引数にとる既知関数の表。strMask のビット i が立っていれば第 i 引数が C 文字列。
// 入力文字列だけを対象にする（出力バッファ=呼び出し前は未初期化なので対象外。例 strcpy の dst）。
namespace {
// 引数ビットマスク。strMask: C 文字列 / handleMask: dlopen ハンドル(RTLD_* 定数化) /
// sizeMask: サイズ(10 進) / valMask: バイト値(memset の fill。10 進＋可読文字)。
struct StrApi { const char* name; unsigned strMask; unsigned handleMask; unsigned sizeMask; unsigned valMask; };
const StrApi kStrApis[] = {
  {"dlsym",        1u<<1, 1u<<0},          // dlsym(handle, name): handle は RTLD_* 定数のことがある
  {"dlopen",       1u<<0},
  {"strcmp",       (1u<<0)|(1u<<1)},
  {"strncmp",      (1u<<0)|(1u<<1)},
  {"strcasecmp",   (1u<<0)|(1u<<1)},
  {"strncasecmp",  (1u<<0)|(1u<<1)},
  {"strcpy",       1u<<1},                 // strcpy(dst, src): src のみ
  {"strncpy",      1u<<1},
  {"stpcpy",       1u<<1},
  {"strcat",       (1u<<0)|(1u<<1)},
  {"strncat",      (1u<<0)|(1u<<1)},
  {"strlen",       1u<<0},
  {"strstr",       (1u<<0)|(1u<<1)},
  {"strcasestr",   (1u<<0)|(1u<<1)},
  {"strchr",       1u<<0},                 // strchr(s, c): s のみ
  {"strrchr",      1u<<0},
  {"strdup",       1u<<0},
  {"strtol",       1u<<0}, {"strtoul", 1u<<0}, {"strtoll", 1u<<0}, {"strtod", 1u<<0},
  {"atoi",         1u<<0}, {"atol", 1u<<0}, {"atof", 1u<<0},
  {"getenv",       1u<<0},
  {"setenv",       (1u<<0)|(1u<<1)},       // setenv(name, value, overwrite)
  {"unsetenv",     1u<<0},
  {"putenv",       1u<<0},
  {"system",       1u<<0},
  {"popen",        (1u<<0)|(1u<<1)},
  {"open",         1u<<0},                 // open(path, flags, ...)
  {"openat",       1u<<1},                 // openat(fd, path, ...)
  {"fopen",        (1u<<0)|(1u<<1)},
  {"freopen",      (1u<<0)|(1u<<1)},
  {"access",       1u<<0},
  {"stat",         1u<<0}, {"lstat", 1u<<0}, {"unlink", 1u<<0}, {"remove", 1u<<0},
  {"mkdir",        1u<<0}, {"rmdir", 1u<<0}, {"chdir", 1u<<0}, {"chmod", 1u<<0},
  {"puts",         1u<<0},
  {"fputs",        1u<<0},                 // fputs(s, stream)
  {"perror",       1u<<0},
  {"printf",       1u<<0},                 // printf(fmt, ...)
  {"fprintf",      1u<<1},                 // fprintf(stream, fmt, ...)
  {"sprintf",      1u<<1},                 // sprintf(buf, fmt, ...)
  {"snprintf",     1u<<2},                 // snprintf(buf, n, fmt, ...)
  {"getprop",      1u<<0}, {"__system_property_get", 1u<<0},
  // メモリ確保・操作系（サイズ/値を 10 進で）。strMask/handleMask は 0。
  {"malloc",       0, 0, 1u<<0},                       // malloc(size)
  {"valloc",       0, 0, 1u<<0},
  {"calloc",       0, 0, (1u<<0)|(1u<<1)},             // calloc(count, size)
  {"realloc",      0, 0, 1u<<1},                       // realloc(ptr, size)
  {"reallocf",     0, 0, 1u<<1},
  {"aligned_alloc",0, 0, (1u<<0)|(1u<<1)},             // aligned_alloc(alignment, size)
  {"posix_memalign",0,0, (1u<<1)|(1u<<2)},             // posix_memalign(memptr, alignment, size)
  {"memcpy",       0, 0, 1u<<2},                       // memcpy(dst, src, n)
  {"memmove",      0, 0, 1u<<2},                       // memmove(dst, src, n)
  {"memcmp",       0, 0, 1u<<2},                       // memcmp(a, b, n)
  {"bcopy",        0, 0, 1u<<2},                       // bcopy(src, dst, n)
  {"bzero",        0, 0, 1u<<1},                       // bzero(dst, n)
  {"memset",       0, 0, 1u<<2, 1u<<1},                // memset(dst, c, n): c は値, n はサイズ
  // 最適化/FORTIFY で展開される _chk 版（__memset_chk 等。先頭 _ を剥がすと "memset_chk"）。
  // 末尾の destlen は多くが SIZE_MAX(=不明) で雑音になるので出さない。先頭引数は基底関数と同じ。
  {"memset_chk",   0, 0, 1u<<2, 1u<<1},                // __memset_chk(dst, c, len, destlen)
  {"memcpy_chk",   0, 0, 1u<<2},                       // __memcpy_chk(dst, src, len, destlen)
  {"memmove_chk",  0, 0, 1u<<2},
  {"strcpy_chk",   1u<<1},                             // __strcpy_chk(dst, src, destlen)
  {"stpcpy_chk",   1u<<1},
  {"strcat_chk",   (1u<<0)|(1u<<1)},
  {"strncpy_chk",  1u<<1, 0, 1u<<2},                   // __strncpy_chk(dst, src, len, destlen)
  {"strncat_chk",  (1u<<0)|(1u<<1), 0, 1u<<2},
};
} // namespace

// アドレスを推定解釈して "$rbp-0x20" / "<sym>+0x10" / "current+0x1234" / "<image>+0xNN" を返す。
// 現フレーム内（fp/sp の ±128KB）→ レジスタ相対、シンボルに当たればシンボル相対、PC と同じ
// イメージ内（シンボル無し）→ current 相対、別イメージ → イメージ名相対。どれにも当たらなければ
// 空（＝呼び出し側は生アドレス表示のまま）。ヒープや小さな整数は空になる。
std::string Session::describePtr(uint64_t addr) {
  if (!addr || !stopped_.load() || !target_.isAttached()) return std::string();
  Arch& a = target_.arch();
  uint64_t fpv = a.fp(stopState_.data());
  uint64_t spv = a.sp(stopState_.data());
  uint64_t pcv = a.pc(stopState_.data());
  bool isArm = std::string(a.name()) == "arm64";
  auto off = [](int64_t d) -> std::string {
    char b[32]; snprintf(b, sizeof(b), "%s0x%llx", d < 0 ? "-" : "+", (unsigned long long)(d < 0 ? -d : d)); return b;
  };
  const int64_t WIN = 0x20000;                      // 128KB: この範囲ならフレーム内とみなす
  if (fpv) { int64_t d = (int64_t)(addr - fpv); if (d <= WIN && d >= -WIN) return std::string("$") + (isArm ? "x29" : "rbp") + off(d); }
  if (spv) { int64_t d = (int64_t)(addr - spv); if (d <= WIN && d >= -WIN) return std::string("$") + (isArm ? "sp" : "rsp") + off(d); }
  const Image* img = images_.byAddress(addr);
  if (img) {
    std::string s = symbolName(addr);
    if (!s.empty() && s != img->name) return s;     // 実シンボル（関数/データ）に当たった
    int64_t o = (int64_t)(addr - img->loadAddr);    // シンボル無し → イメージ基準
    const Image* pcImg = images_.byAddress(pcv);
    return (img == pcImg ? std::string("current") : img->name) + off(o);
  }
  return std::string();                             // ヒープ等は未解釈（生アドレス）
}

std::string Session::describeCallArgs(uint64_t target) {
  if (!stopped_.load() || !target_.isAttached() || target == 0) return std::string();
  Arch& a = target_.arch();

  // 飛び先のシンボルから関数名を取り出す。PLT スタブは "name [stub]"、通常は "name+0xNN"。
  std::string sym = symbolName(target);
  if (sym.empty()) return std::string();
  size_t sp = sym.find(" [");                  // " [stub]" / " [symbol stub]" を剥がす
  if (sp != std::string::npos) sym = sym.substr(0, sp);
  size_t plus = sym.find('+');
  if (plus != std::string::npos) sym = sym.substr(0, plus);
  while (!sym.empty() && sym[0] == '_') sym.erase(sym.begin()); // 先頭アンダースコアを剥がす

  // --- Objective-C: objc_msgSend 系は 第1引数=レシーバ, 第2引数=セレクタ(SEL=メソッド名の C 文字列) ---
  // レシーバがクラスなら +[Class method]（クラスメソッド）、インスタンスなら isa を辿って
  // -[Class method]（インスタンスメソッド）として整形する。クラス名はシンボル(_OBJC_CLASS_$_…)で引く。
  {
    bool isSuper = (sym == "objc_msgSendSuper" || sym == "objc_msgSendSuper2" ||
                    sym.rfind("objc_msgSendSuper2$", 0) == 0 || sym.rfind("objc_msgSendSuper$", 0) == 0);
    // arm64 の既定はセレクタスタブ ABI（_objc_msgSend$poke のように名前にセレクタが埋まる。x1 には載らない）。
    bool isSelStub = sym.rfind("objc_msgSend$", 0) == 0;
    bool isSend  = isSuper || isSelStub || sym == "objc_msgSend" ||
                   sym == "objc_msgSend_stret" || sym == "objc_msgSend_fpret";
    if (isSend) {
      // セレクタスタブ名からセレクタを取り出す（埋まっていればそれを優先。'$' の後ろ）。
      std::string stubSel;
      { size_t d = sym.find('$'); if (d != std::string::npos) stubSel = sym.substr(d + 1); }
      std::string dispName = stubSel.empty() ? sym : sym.substr(0, sym.find('$')); // 表示は objc_msgSend[Super] に揃える
      auto readPtr = [&](uint64_t at, uint64_t& out) -> bool {
        out = 0; size_t n = 0; target_.readMemory(at, &out, 8, &n); return n >= 8;
      };
      // クラス名を _OBJC_CLASS_$_<名前> シンボルから引く（そのアドレスがクラスオブジェクトのとき）。
      auto classNameAt = [&](uint64_t addr) -> std::string {
        if (!addr) return std::string();
        std::string s = symbolName(addr);
        if (s.rfind("OBJC_CLASS_$_", 0) != 0) return std::string();
        s = s.substr(13);                         // "OBJC_CLASS_$_" を剥がす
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
      // tagged pointer のクラス名を解決。ランタイムの公開デバッグ変数（objc_debug_taggedpointer_*）を使う。
      // isa/クラス解決では obfuscator は使わず「生ポインタ」から slot を取り出し classes[] を引く
      // （objc_object::getIsa と同じ。obfuscator はペイロード符号化 API 用で、クラス引きには無関係）。
      // classes[slot] が __NSUnrecognizedTaggedPointer 番人なら拡張タグ（ext_classes[ext_slot]）。
      auto taggedClassName = [&](uint64_t recv) -> std::string {
        uint64_t mask = readU(symAddr("objc_debug_taggedpointer_mask"), 8);
        if (!mask || (recv & mask) != mask) return std::string(); // tagged でない
        uint64_t slotShift = readU(symAddr("objc_debug_taggedpointer_slot_shift"), 4);
        uint64_t slotMask = readU(symAddr("objc_debug_taggedpointer_slot_mask"), 8);
        uint64_t classesA = symAddr("objc_debug_taggedpointer_classes");
        if (!slotMask || !classesA) return std::string();
        uint64_t slot = (recv >> slotShift) & slotMask;
        std::string nm = classNameAt(readU(classesA + slot * 8, 8));
        if (nm.empty() || nm == "__NSUnrecognizedTaggedPointer") { // 拡張タグへ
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

      // セレクタ: スタブ名に埋まっていればそれを使う。無ければ SEL(第2引数=メソッド名の C 文字列)を読む。
      std::string method = stubSel;
      if (method.empty()) {
        uint64_t selp = a.callArgReg(stopState_.data(), 1);
        if (selp) {
          char sb[128] = {}; size_t n = 0;
          target_.readMemory(selp, sb, sizeof(sb) - 1, &n);
          for (size_t i = 0; i < sizeof(sb) - 1 && sb[i]; i++) {
            unsigned char c = (unsigned char)sb[i];
            if (!isprint(c)) { method.clear(); break; }   // 文字列でない → SEL でないと判断
            method += (char)c;
            if (method.size() > 80) break;
          }
        }
      }

      // レシーバ → クラス名と呼び出し種別（+:クラスメソッド / -:インスタンスメソッド）。
      uint64_t recv = a.callArgReg(stopState_.data(), 0);
      std::string cls; char kind = ' ';
      if (isSuper) {
        // arg0 = struct objc_super { id receiver; Class super_class; } → 送り先は super_class。
        uint64_t sup = 0;
        if (recv && readPtr(recv + 8, sup)) { cls = classNameAt(sup); kind = '-'; }
      } else {
        cls = classNameAt(recv);                   // recv 自体がクラス＝クラスメソッド
        if (!cls.empty()) kind = '+';
        else {                                     // インスタンスメソッド
          std::string tc = taggedClassName(recv);  // まず tagged pointer として解決
          if (!tc.empty()) { cls = tc; kind = '-'; }
          else {                                   // 通常のオブジェクト: recv->isa を辿る
            uint64_t isa = 0;
            if (recv && readPtr(recv, isa)) { cls = classNameAt(isa & a.objcIsaMask()); if (!cls.empty()) kind = '-'; }
          }
        }
      }

      if (method.empty() && cls.empty()) return std::string(); // 何も分からない → 注釈しない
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

  // dlopen ハンドルの擬似定数（RTLD_*）。実体ポインタなら nullptr。
  auto dlHandle = [](uint64_t v) -> const char* {
    if (v == (uint64_t)(intptr_t)RTLD_NEXT)    return "RTLD_NEXT";
    if (v == (uint64_t)(intptr_t)RTLD_DEFAULT) return "RTLD_DEFAULT";
    if (v == (uint64_t)(intptr_t)RTLD_SELF)    return "RTLD_SELF";
#ifdef RTLD_MAIN_ONLY
    if (v == (uint64_t)(intptr_t)RTLD_MAIN_ONLY) return "RTLD_MAIN_ONLY";
#endif
    return nullptr;
  };

  // 注目する引数の最上位ビットまで並べる。文字列=中身／ハンドル=定数名／サイズ=10進／値=10進(+可読文字)／他=hex。
  unsigned any = api->strMask | api->handleMask | api->sizeMask | api->valMask;
  int maxArg = 0;
  for (int i = 0; i < 6; i++) if (any & (1u << i)) maxArg = i;
  std::string args;
  for (int i = 0; i <= maxArg; i++) {
    if (i) args += ", ";
    uint64_t v = a.callArgReg(stopState_.data(), i);
    char hex[24]; snprintf(hex, sizeof(hex), "0x%llx", (unsigned long long)v);
    const char* hc = (api->handleMask & (1u << i)) ? dlHandle(v) : nullptr;
    if (api->strMask & (1u << i)) args += std::string(hex) + " " + cstr(v);
    else if (hc)                  args += hc;             // RTLD_DEFAULT 等
    else if (api->sizeMask & (1u << i)) args += std::to_string((unsigned long long)v); // サイズは 10 進
    else if (api->valMask & (1u << i)) {                 // memset の fill 値（下位バイト）
      unsigned b = (unsigned)(v & 0xff);
      char vb[24]; snprintf(vb, sizeof(vb), "%u", b);
      args += vb;
      if (isprint(b)) { args += " '"; args += (char)b; args += "'"; }
    }
    else { // ポインタ/アドレス引数: 生アドレス＋推定解釈（当たれば "(…)" を添える）
      std::string interp = describePtr(v);
      args += std::string(hex) + (interp.empty() ? std::string() : (" (" + interp + ")"));
    }
  }
  return sym + "(" + args + ")";
}

void Session::detach() {
  stopSyscallWatch();  // consumer スレッドを target 破棄前に必ず止める
  stopSymbolWarming(); // target 破棄前に warming スレッドを必ず止める
  if (!target_.isAttached()) return;
  stopExitMonitor();
  if (stopped_ && manualStop_) {
    // Ctrl+C 停止中: タスクは suspend 済み。ここで後片付けして再開する。
    bps_.removeAll();
    writeHwToThreads(); // デバッグレジスタも全消去
    setStep(stopThread_, false);
    stepping_.clear(); stepOverCount_.clear(); temps_.clear(); hwRearmIds_.clear(); watchStepId_ = -1;
    target_.resume();
    stopped_ = false; manualStop_ = false;
  } else if (stopped_) {
    // 例外スレッドにクリーンな再開を任せ、完了を待つ
    decide(Resume::Detach);
    std::unique_lock<std::mutex> lk(m_);
    ackCv_.wait(lk, [this] { return detachAck_; });
    detachAck_ = false;
  } else {
    // 実行中: こちらで一瞬止めてブレイクを全部外す
    target_.suspend();
    bps_.removeAll();
    writeHwToThreads(); // デバッグレジスタも全消去
    target_.resume();
  }
  es_.uninstall();
  target_.detach();
  dyldNotifyAddr_ = 0; stopIsImageLoad_ = false; // 次の起動/アタッチで通知フックを張り直す
  threadNotifyAddr_ = 0; stopIsThreadStart_ = false; // 新スレッド追従フックも同様にリセット
}

void Session::decide(Resume r) {
  { std::lock_guard<std::mutex> lk(m_); decision_ = r; }
  resumeCv_.notify_one();
}

// 全スレッドのデバッグレジスタへ現在の HW ブレイク集合を反映。呼び出し側がタスク停止を保証する。
void Session::writeHwToThreads() {
  if (!target_.isAttached()) return;
  std::vector<uint8_t> ds(arch().debugStateCount() * sizeof(natural_t), 0);
  for (auto t : target_.threads()) {
    if (!target_.getDebugState(t, ds.data())) continue; // 既存の SS 等を保つため read-modify-write
    bps_.applyHwInto(ds.data());
    target_.setDebugState(t, ds.data());
  }
}

void Session::syncHwBreaks() {
  if (!target_.isAttached()) return;
  bool needSuspend = !stopped_.load(); // 停止中はタスク凍結済み。実行中なら一瞬止める。
  if (needSuspend) target_.suspend();
  writeHwToThreads();
  // HW ブレイクの有無に合わせて、新スレッド追従フック（_pthread_start）を張る/外す。
  // これで HW ブレイク設定直後に生成される新スレッドも、生成時に自動で武装される。
  ensureThreadNotifier();
  if (needSuspend) target_.resume();
}

void Session::clearHwHitOn(thread_act_t t) {
  std::vector<uint8_t> ds(arch().debugStateCount() * sizeof(natural_t), 0);
  if (!target_.getDebugState(t, ds.data())) return;
  arch().clearHwHitStatus(ds.data());
  target_.setDebugState(t, ds.data());
}

// __TEXT セグメントの内容をディスク上の Mach-O ファイルから読み直してメモリへ書き戻す（復元）。
// fat バイナリは対象 arch のスライスを探してその先頭オフセットを fileoff に加える。
size_t Session::restoreTextSegment(const Image& img, std::string& err) {
  if (!target_.isAttached()) { err = "アタッチしていません"; return 0; }
  const Segment* text = nullptr;
  for (const auto& s : img.segments) if (s.name == "__TEXT") { text = &s; break; }
  if (!text) { err = img.name + " に __TEXT セグメントがありません"; return 0; }
  if (text->filesize == 0) { err = "__TEXT のファイルサイズが 0 です"; return 0; }

  FILE* f = fopen(img.path.c_str(), "rb");
  if (!f) { err = "ファイルを開けません: " + img.path; return 0; }

  // fat(universal) バイナリなら、対象 arch のスライスの先頭オフセットを求める（thin なら 0）。
  uint64_t sliceOff = 0;
  uint32_t magic = 0;
  if (fread(&magic, 1, 4, f) == 4 && (magic == FAT_MAGIC || magic == FAT_CIGAM ||
                                      magic == FAT_MAGIC_64 || magic == FAT_CIGAM_64)) {
    bool is64 = (magic == FAT_MAGIC_64 || magic == FAT_CIGAM_64);
    uint32_t nfat = 0; (void)fread(&nfat, 1, 4, f); nfat = OSSwapBigToHostInt32(nfat);
    cpu_type_t want = arch().cpuType();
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
    if (!found) { fclose(f); err = "fat バイナリに対象 arch のスライスが見つかりません"; return 0; }
  }

  std::vector<uint8_t> buf(text->filesize);
  if (fseeko(f, (off_t)(sliceOff + text->fileoff), SEEK_SET) != 0 ||
      fread(buf.data(), 1, buf.size(), f) != buf.size()) {
    fclose(f); err = "ファイルから __TEXT を読めません"; return 0;
  }
  fclose(f);

  uint64_t memAddr = text->vmaddr + img.slide; // 実行時アドレス（__TEXT は通常 loadAddr に一致）
  if (!target_.writeMemory(memAddr, buf.data(), buf.size())) { err = "メモリへ書き戻せません（保護変更に失敗）"; return 0; }
  bps_.reinstallSoftInRange(memAddr, buf.size()); // 上書きで消えたソフトブレイク(INT3)を張り直す
  return buf.size();
}

// ウォッチ命中の判定。x86 は DR6 の発火ビットからスロットを得てウォッチを特定し、DR6 をクリアする。
// arm64 は debug state からは特定できないので、有効なウォッチの先頭を暫定採用する（どれが鳴ったかは不明）。
const Breakpoint* Session::detectWatchHit(thread_act_t thread) {
  const Breakpoint* anyEnabledWatch = nullptr;
  for (const auto& b : bps_.list()) if (b.hw && b.watch && b.enabled) { anyEnabledWatch = &b; break; }
  if (!anyEnabledWatch) return nullptr; // そもそもウォッチが無ければウォッチ命中ではない

  std::vector<uint8_t> ds(arch().debugStateCount() * sizeof(natural_t), 0);
  if (!target_.getDebugState(thread, ds.data())) return anyEnabledWatch;
  int slot = arch().hwBreakHit(ds.data());
  arch().clearHwHitStatus(ds.data());
  target_.setDebugState(thread, ds.data()); // 発火ビットを消して戻す

  if (slot >= 0)
    for (const auto& b : bps_.list())
      if (b.hw && b.watch && b.enabled && b.slot == slot) return &b;
  return anyEnabledWatch; // スロット不明（arm64）: 暫定
}

void Session::interrupt() {
  if (!target_.isAttached()) return;
  std::lock_guard<std::mutex> lk(m_);
  if (stopped_.load()) return; // 既に停止中（例外や別の割り込み）
  Arch& a = target_.arch();
  target_.suspend(); // タスク全体を凍結
  auto threads = target_.threads();
  if (threads.empty()) { target_.resume(); return; }
  thread_act_t t = threads[0];
  target_.getThreadState(t, stopState_.data());
  stopPc_ = a.pc(stopState_.data());
  stopThread_ = t;
  manualStop_ = true;
  lastWatchId_ = -1;
  stopExc_ = 0;
  stopIsSyscallCatch_ = false;
  clearTemps();                // 進行中の step-over 一時ブレイクを後始末（Ctrl+C でも外す）
  stopped_ = true;
  queue_.push({Event::Stopped, 0});
}

// Ctrl+C 停止からの再開（例外スレッドは待機していないのでこちらで applyResume する）
void Session::resumeManual(Resume r) {
  stopped_ = false;
  manualStop_ = false;
  applyResume(r, stopThread_);
}

void Session::cont()       { if (manualStop_) resumeManual(Resume::Cont);       else decide(Resume::Cont); }
void Session::stepInto()   { if (manualStop_) resumeManual(Resume::Step);       else decide(Resume::Step); }
void Session::stepOver()   { if (manualStop_) resumeManual(Resume::StepOver);   else decide(Resume::StepOver); }
void Session::stepOverHw() { if (manualStop_) resumeManual(Resume::StepOverHw); else decide(Resume::StepOverHw); }

// 対象プロセス内で callee(args...) を呼ぶ（call コマンド）。停止中（例外停止）のみ・同期ブロッキング。
// 透過実行: 停止スレッドの全状態を保存→引数配置・PC=callee・戻り番地=スクラッチ RX ページの一時トラップ→
// 他スレッド凍結（案A）→ decide(Resume::Call) で例外スレッドを起こし素直に再開。戻り番地トラップ到達を
// onException が捕え resolvePendingCall が戻り値を読み・全状態を復元・凍結解除して本メソッドを起こす。
bool Session::callFunction(uint64_t callee, const std::vector<uint64_t>& args,
                           CallOutcome& out, std::string& err) {
  if (!target_.isAttached()) { err = "先に attach してください"; return false; }
  if (!stopped_.load())      { err = "call は停止中のみ（まずブレイク等で停止してから）"; return false; }
  if (manualStop_)           { err = "この停止では call できません（Ctrl+C 停止中。例外停止＝ブレイク等で停止してから）"; return false; }
  if (pendingCall_.active)   { err = "ほかの call を実行中です"; return false; }

  Arch& a = target_.arch();
  if ((int)args.size() > a.callArgRegCount()) {
    char b[96]; snprintf(b, sizeof(b), "引数が多すぎます（レジスタ渡しは最大 %d 本。第1弾はスタック渡し非対応）", a.callArgRegCount());
    err = b; return false;
  }
  thread_act_t T = stopThread_;
  if (T == 0) { err = "停止スレッドが不明です"; return false; }

  std::vector<uint8_t> saved = stopState_; // 呼び出し前の全レジスタ（復元用コピー）

  // 戻り番地トラップ（スクラッチ 1 ページ・実行権付き）。
  const size_t kScratch = 0x1000;
  uint64_t retTrap = 0;
  if (!target_.allocateScratch(kScratch, retTrap)) { err = "スクラッチ領域を確保できません"; return false; }
  bps_.addSoft(retTrap); // 戻り番地に INT3/BRK を物理的に置く（物理層のみ。ユーザ bp 一覧には出さない）

  // 呼び出し足場: 引数レジスタ → PC=callee・戻り番地=retTrap・スタック整列。
  std::vector<uint8_t> frame = saved;
  for (size_t i = 0; i < args.size(); i++) a.setCallArgReg(frame.data(), (int)i, args[i]);
  auto writeMem = [this](uint64_t addr, const void* buf, size_t n) { return target_.writeMemory(addr, buf, n); };
  if (!a.setupCallFrame(frame.data(), callee, retTrap, writeMem)) {
    bps_.removeSoft(retTrap);
    target_.freeScratch(retTrap, kScratch);
    err = "呼び出し足場を組めません（スタック書込失敗）"; return false;
  }

  // 案A: 対象スレッド以外を凍結（レース回避。ロック保持スレッドを止めると callee がデッドロックし得るが、
  // その場合も戻ってこないだけで、第1弾では自動タイムアウト無し＝呼び出し側の責任）。
  std::vector<thread_act_t> suspended;
  for (thread_act_t t : target_.threads())
    if (t != T && target_.suspendThread(t)) suspended.push_back(t);

  pendingCall_ = PendingCall{};
  pendingCall_.active = true;
  pendingCall_.thread = T;
  pendingCall_.retTrap = retTrap;
  pendingCall_.scratchSize = kScratch;
  pendingCall_.saved = saved;              // 復元用
  pendingCall_.suspended = std::move(suspended);

  // 足場を対象へ反映（PC=callee、引数、戻り番地スタック）。状態は Stopped のまま＝透過実行。
  target_.setThreadState(T, frame.data());
  stopState_ = frame;
  stopPc_ = callee;

  decide(Resume::Call); // 例外スレッドが applyResume(Call) で素直に再開する

  // 戻り番地トラップ到達（or 中断）を onException→resolvePendingCall が処理して done にする。
  {
    std::unique_lock<std::mutex> lk(callMu_);
    callDoneCv_.wait(lk, [this] { return pendingCall_.done; });
  }
  out.returned = pendingCall_.returned;
  out.returnValue = pendingCall_.returnValue;
  out.stopPc = pendingCall_.interruptPc;
  pendingCall_ = PendingCall{}; // 完了・後始末は resolvePendingCall 済み
  return true;
}

// onException 冒頭から呼ぶ。進行中の call の戻り番地トラップ到達／中断を処理する。
// true を返したら呼び出し側は「静かに再停止」する（停止イベントを出さない）。
bool Session::resolvePendingCall(thread_act_t thread, exception_type_t exc, uint64_t pc,
                                 const std::vector<uint8_t>& ts) {
  if (!pendingCall_.active) return false;
  Arch& a = target_.arch();
  // 戻り番地トラップ命中か。x86 の INT3 は pc=命令の次なので softBreakPcBackup 分戻して比較する。
  uint64_t at = (exc == EXC_BREAKPOINT) ? (pc - a.softBreakPcBackup()) : pc;
  bool atReturn = (thread == pendingCall_.thread && exc == EXC_BREAKPOINT && at == pendingCall_.retTrap);

  bool returned = false; uint64_t retVal = 0, interruptPc = 0;
  if (atReturn) {
    returned = true;
    retVal = a.returnValueReg(ts.data()); // 復元前に読む（rax / x0）
  } else {
    interruptPc = pc; // callee 内クラッシュ／ユーザ bp 命中など
  }

  // 後始末: 戻り番地トラップを外し、呼び出し前の全状態へ復元、凍結した他スレッドを戻し、スクラッチ解放。
  bps_.removeSoft(pendingCall_.retTrap);
  stopState_ = pendingCall_.saved;
  target_.setThreadState(thread, stopState_.data());
  stopPc_ = a.pc(stopState_.data());
  stopThread_ = thread;
  stopExc_ = 0;          // クリーンな停止へ戻す（クラッシュ中断でも対象は巻き戻るので例外は消す）
  lastWatchId_ = -1;
  for (thread_act_t t : pendingCall_.suspended) target_.resumeThread(t);
  target_.freeScratch(pendingCall_.retTrap, pendingCall_.scratchSize);

  // 結果を埋めて callFunction を起こす。状態は呼び出し前の Stopped のまま（イベントは出さない）。
  {
    std::lock_guard<std::mutex> lk(callMu_);
    pendingCall_.returned = returned;
    pendingCall_.returnValue = retVal;
    pendingCall_.interruptPc = interruptPc;
    manualStop_ = false;
    stopped_ = true;      // 呼び出し前と同じ「停止」状態へ戻す
    pendingCall_.done = true;
  }
  callDoneCv_.notify_one();
  return true;
}

// 一時ブレイクを 1 本置いて temps_ で追跡する。hw=true なら HW 実行ブレイクを試み、空き
// デバッグレジスタが無ければソフト(INT3/BRK)へフォールバックする。呼び出し時タスクは停止/凍結済み。
void Session::addTemp(uint64_t addr, bool hw) {
  TempBp t; t.addr = addr;
  if (hw && bps_.addTempHw(addr)) {
    t.hw = true;            // HW 一時ブレイク（デバッグレジスタ）
    writeHwToThreads();     // 全スレッドのデバッグレジスタへ反映（タスク凍結中に行う）
  } else {
    t.owned = !bps_.has(addr); // 既存（ユーザ bp / dyld 通知）でなければ自分が INT3 を張る
    bps_.addSoft(addr);        // 既存ならそのまま流用（二重には張らない）
  }
  temps_.push_back(t);
}

// 追跡中の一時ブレイクを全部外して元へ戻す。どの停止でも呼び、孤児化や入れ子 step-over の
// 取りこぼしを防ぐ。soft は「自分が張った分」だけ戻し、同じ番地のユーザ bp は消さない。
void Session::clearTemps() {
  if (temps_.empty()) return;
  bool hwTouched = false;
  for (const auto& t : temps_) {
    if (t.hw) { bps_.removeTempHw(t.addr); hwTouched = true; }
    else if (t.owned) bps_.removeSoft(t.addr);
  }
  temps_.clear();
  if (hwTouched) writeHwToThreads(); // 外した HW 一時ブレイクをデバッグレジスタへ反映
}

bool Session::isTempSoftAt(uint64_t addr) const {
  for (const auto& t : temps_) if (!t.hw && t.addr == addr) return true;
  return false;
}

bool Session::setRegister(const std::string& name, uint64_t value) {
  if (!stopped_.load()) return false;
  Arch& a = target_.arch();
  if (!a.writeRegisterByName(stopState_.data(), name, value)) return false;
  if (!target_.setThreadState(stopThread_, stopState_.data())) return false;
  stopPc_ = a.pc(stopState_.data()); // pc を書き換えた場合に表示用も合わせる
  return true;
}

void Session::setStep(thread_act_t t, bool on) {
  Arch& a = target_.arch();
  if (a.singleStepUsesDebugState()) {
    std::vector<uint8_t> ds(a.debugStateCount() * sizeof(natural_t), 0);
    target_.getDebugState(t, ds.data());
    a.setSingleStep(ds.data(), on);
    target_.setDebugState(t, ds.data());
  } else {
    std::vector<uint8_t> ts(a.threadStateCount() * sizeof(natural_t), 0);
    target_.getThreadState(t, ts.data());
    a.setSingleStep(ts.data(), on);
    target_.setThreadState(t, ts.data());
  }
}

kern_return_t Session::onException(thread_act_t thread, exception_type_t exc,
                                   const int64_t* codes, int n) {
  Arch& a = target_.arch();
  target_.suspend(); // 判断・停止中はタスク全体を凍結
  stopIsSyscallCatch_ = false; // 例外由来の停止（syscall キャッチではない）
  stopIsImageLoad_ = false;    // 既定。dyld 通知フック命中時のみ下で true
  stopIsThreadStart_ = false;  // 既定。_pthread_start 通知フック命中時のみ下で true

  std::vector<uint8_t> ts(a.threadStateCount() * sizeof(natural_t), 0);
  target_.getThreadState(thread, ts.data());
  uint64_t pc = a.pc(ts.data());

  // 進行中の call（疑似呼び出し）があれば最優先で処理する。戻り番地トラップ到達なら戻り値を取り、
  // callee 内クラッシュ／ユーザ bp 命中なら中断扱い。どちらも全状態を呼び出し前へ巻き戻し、停止イベントを
  // 出さずに「静かに再停止」する（callFunction が結果を受け取り、UI から見れば停止位置は不変）。
  if (pendingCall_.active && resolvePendingCall(thread, exc, pc, ts)) {
    Resume d;
    {
      std::unique_lock<std::mutex> lk(m_);
      resumeCv_.wait(lk, [this] { return decision_ != Resume::None; });
      d = decision_;
      decision_ = Resume::None;
    }
    stopped_ = false;
    applyResume(d, thread);
    return KERN_SUCCESS;
  }

  // ブレイク由来でない例外（不正アドレス参照・不正命令・算術例外など）＝クラッシュ。
  // ブレイク／ステップの張り直しロジックは通さず、停止理由を添えてそのまま止める。
  // PC はフォルトした命令そのものを指す（巻き戻し不要）。
  if (exc != EXC_BREAKPOINT) {
    stopExc_ = exc;
    stopCode0_ = (n > 0) ? codes[0] : 0;
    stopCode1_ = (n > 1) ? codes[1] : 0;
    lastWatchId_ = -1;
    // クラッシュで全ステップを中断。またぎ中に外していたソフトブレイクを全部戻し、TF/SS を落として
    // 状態を捨てる（この後ユーザは detach か cont=シグナル通過で終了する）。
    for (auto& kv : stepping_) setStep(kv.first, false);
    for (auto& kv : stepOverCount_) bps_.addSoft(kv.first);
    stepOverCount_.clear();
    stepping_.clear();
    if (!hwRearmIds_.empty()) {
      for (int id : hwRearmIds_) bps_.hwTransientEnable(id);
      hwRearmIds_.clear();
      writeHwToThreads();
    }
    stopPc_ = pc;

    target_.getThreadState(thread, stopState_.data());
    stopThread_ = thread;
    manualStop_ = false; // 例外スレッドが resume 決定を待つ
    stopped_ = true;
    queue_.push({Event::Stopped, 0});

    Resume d;
    {
      std::unique_lock<std::mutex> lk(m_);
      resumeCv_.wait(lk, [this] { return decision_ != Resume::None; });
      d = decision_;
      decision_ = Resume::None;
    }
    stopped_ = false;
    applyResume(d, thread);
    return KERN_SUCCESS;
  }

  stopExc_ = 0; // 通常のブレイク/ステップ停止
  // このスレッドが単一ステップ中だったか（スレッド別）。別スレッドの状態に惑わされない。
  auto stepIt = stepping_.find(thread);
  bool wasStepping = (stepIt != stepping_.end());
  lastWatchId_ = -1; // 既定。ウォッチ命中時のみ下で設定

  // SS/TF は HW ブレイクの書き戻しより先に落とす。arm64 では SS が立ったままの debug state を
  // writeHwToThreads で書き戻すと、カーネルが次の 1 命令ぶんのステップを再予約し、
  // cont でまたいだ直後に余計なステップ例外で止まる（HW 実行ブレイクの c で +4 停止）。
  if (wasStepping) {
    setStep(thread, false);
    // このスレッドのまたぎ対象。最後のステッパが抜けたらソフトブレイクを張り直す（参照カウント）。
    if (stepIt->second.rearmValid) {
      auto cit = stepOverCount_.find(stepIt->second.rearmAddr);
      if (cit != stepOverCount_.end() && --cit->second <= 0) {
        stepOverCount_.erase(cit);
        bps_.addSoft(stepIt->second.rearmAddr);
      }
    }
  }
  // またぎステップ中だけ外していた HW ブレイク/ウォッチを戻す（タスクは suspend 済み）
  if (!hwRearmIds_.empty()) {
    for (int id : hwRearmIds_) bps_.hwTransientEnable(id);
    hwRearmIds_.clear();
    writeHwToThreads();
  }

  if (wasStepping) {
    bool stopAfter = stepIt->second.stopAfter;
    stepping_.erase(stepIt); // このスレッドのステップ完了
    if (!stopAfter) {
      // cont で bp をまたいだだけ → ユーザ停止せず走行継続
      target_.resume();
      return KERN_SUCCESS;
    }
    stopPc_ = pc; // step が着地 → ここで停止
  } else {
    // 新規のソフトブレイク #BP。PC を命令先頭へ戻す。
    uint64_t at = pc - a.softBreakPcBackup();
    const Breakpoint* hwb = bps_.userAt(pc); // HW は PC が命令そのもの（巻き戻し不要）
    // at がいま別スレッドのまたぎで一時除去中でも、この命中は本物のブレイク命中（除去前に踏んで
    // 例外が後から届いた）。取りこぼすと rip を戻さず命令途中から再開してスタックを壊す。
    bool beingStepped = stepOverCount_.count(at) != 0;
    if (bps_.has(at) || beingStepped) { // ソフト(INT3/BRK)命中: ユーザ bp・一時ブレイク・dyld/thread 通知のいずれか
      a.setPc(ts.data(), at);
      target_.setThreadState(thread, ts.data());
      stopPc_ = at;
      if (isTempSoftAt(at) && !bps_.userAt(at)) {
        // step-over の戻り先ソフト一時ブレイク着地（ユーザには数えない）。実体は後段の clearTemps で外す。
      } else if (dyldNotifyAddr_ && at == dyldNotifyAddr_ && !bps_.userAt(at))
        stopIsImageLoad_ = true; // dyld イメージ通知フック命中＝dlopen 等。メインが静かに追従して即 cont する
      else if (threadNotifyAddr_ && at == threadNotifyAddr_ && !bps_.userAt(at))
        stopIsThreadStart_ = true; // _pthread_start 命中＝新スレッド生成。メインが HW を貼り直して即 cont する
      else bps_.onHit(at); // ユーザブレイク命中（一時ブレイクは数えない）
    } else if (hwb && hwb->hw && !hwb->watch && hwb->enabled) {
      stopPc_ = pc;        // HW 実行ブレイク命中
      bps_.onHit(pc);
      clearHwHitOn(thread); // DR6 の発火ビットを消す（次のウォッチ判定が古いビットに惑わされないよう）
    } else if (bps_.hasTempHw(pc)) {
      stopPc_ = pc;        // step-over の戻り先 HW 一時ブレイク着地（ユーザには数えない）。clearTemps で外す。
      clearHwHitOn(thread);
    } else if (const Breakpoint* w = detectWatchHit(thread)) {
      stopPc_ = pc;        // ウォッチポイント命中（PC はアクセス命令、または直後）
      bps_.onHit(w->addr);
      lastWatchId_ = w->id;
      // arm64 はアクセス命令で止まり再実行するので、再開時に 1 命令だけ跨ぐ必要がある。
      if (a.hwWatchStopsBeforeAccess()) watchStepId_ = w->id;
    } else {
      stopPc_ = pc; // 未知のトラップでも一応止める
    }
  }

  // どの停止でも一時ブレイク（step-over の戻り先など）を後始末する（孤児化防止）。
  // ただし dyld イメージ通知／_pthread_start 通知の内部停止は「静かに即 cont」なので、
  // 進行中の step-over を壊さないよう残す。
  if (!stopIsImageLoad_ && !stopIsThreadStart_) clearTemps();

  // ユーザに見せる停止
  target_.getThreadState(thread, stopState_.data()); // PC 補正後の状態
  stopThread_ = thread;
  manualStop_ = false; // これは例外による停止（例外スレッドが待機する）
  stopped_ = true;
  queue_.push({Event::Stopped, 0});

  // resume 決定を待つ
  Resume d;
  {
    std::unique_lock<std::mutex> lk(m_);
    resumeCv_.wait(lk, [this] { return decision_ != Resume::None; });
    d = decision_;
    decision_ = Resume::None;
  }
  stopped_ = false;

  applyResume(d, thread);
  return KERN_SUCCESS;
}

void Session::applyResume(Resume d, thread_act_t thread) {
  Arch& a = target_.arch();

  // クラッシュ停止からの継続/ステップ。未解決のフォルト命令は「またげ」ない
  // （KERN_SUCCESS で再実行しても同じ所でまた落ちる）ので、例外ポートを本来のハンドラへ
  // 戻してから再実行させ、対象を通常どおりクラッシュ終了させる（＝シグナルを通す）。
  // Detach はこの後の共通処理（全ブレイク除去→resume）でクリーンに手放す。
  if (stopExc_ != 0 && d != Resume::Detach) {
    stopExc_ = 0;
    es_.restoreOriginalPorts(); // 以後この対象の例外はこちらへ来ない
    target_.resume();
    return;
  }
  stopExc_ = 0;

  // 現在 PC に張ってあるユーザブレイクを「またぐ」ための一時解除。
  //   SW: INT3 をいったん外し、1 命令後に張り直す（rearmValid_）。
  //   HW: デバッグレジスタ反映を一瞬外し、1 命令後に戻す（hwRearmIds_）。
  // どちらも「外す → 単一ステップ → 戻す」の同じ所作で、x86/arm64 共通に扱える。
  auto uncoverBreakAtPc = [&](StepCtx& sc) -> bool {
    bool covered = false;
    bool hwTouched = false;
    // ソフトブレイク上なら、またぐ間だけ外す。ただし複数スレッドが同じ番地を同時にまたぐ場合、
    // 先頭だけが実際に外し、以降は参照カウントを増やすだけ（最後の 1 つが抜けるまで張り直さない）。
    if (bps_.has(stopPc_) || stepOverCount_.count(stopPc_)) {
      if (bps_.has(stopPc_)) bps_.removeSoft(stopPc_);
      stepOverCount_[stopPc_]++;
      sc.rearmValid = true; sc.rearmAddr = stopPc_;
      covered = true;
    }
    const Breakpoint* ub = bps_.userAt(stopPc_);
    if (ub && ub->hw && !ub->watch && ub->enabled) { // 現在 PC の HW 実行ブレイク
      bps_.hwTransientDisable(ub->id);
      hwRearmIds_.insert(ub->id);
      hwTouched = true; covered = true;
    }
    if (watchStepId_ >= 0) { // arm64: 直前のウォッチ命中を 1 命令跨ぐ
      bps_.hwTransientDisable(watchStepId_);
      hwRearmIds_.insert(watchStepId_);
      watchStepId_ = -1;
      hwTouched = true; covered = true;
    }
    if (hwTouched) writeHwToThreads(); // タスクは suspend 済み
    return covered;
  };

  auto stepOverBreakThenRun = [&](bool stopAfter) {
    StepCtx sc;
    bool covered = uncoverBreakAtPc(sc);
    if (covered || stopAfter) {
      sc.stopAfter = stopAfter;
      stepping_[thread] = sc; // このスレッドを単一ステップ登録（スレッド別）
      setStep(thread, true);
    } else {
      setStep(thread, false);
    }
    target_.resume();
  };

  switch (d) {
    case Resume::Cont:
      stepOverBreakThenRun(false);
      break;

    case Resume::Step: {
      // bp 上なら外して鳴らさず 1 命令、着地で停止
      StepCtx sc; uncoverBreakAtPc(sc); sc.stopAfter = true;
      stepping_[thread] = sc;
      setStep(thread, true);
      target_.resume();
      break;
    }

    case Resume::StepOver:
    case Resume::StepOverHw: {
      // 現在命令を 1 つ逆アセンブルして call なら戻り先に一時 bp を置いて継続。
      // StepOverHw は戻り先を HW ブレイク（デバッグレジスタ）で張る（メモリを書き換えない）。
      uint8_t code[16] = {};
      size_t got = 0;
      target_.readMemory(stopPc_, code, sizeof(code), &got);
      bps_.maskInto(stopPc_, code, got); // bp 上の call は BRK/INT3 に化けているので元命令で判定
      Disassembler dis(a);
      auto insns = dis.disasm(code, got, stopPc_, 1);
      if (!insns.empty() && insns[0].kind == InsnKind::Call) {
        addTemp(stopPc_ + insns[0].size, d == Resume::StepOverHw); // 戻り先に一時ブレイク（HW 不可なら soft）
        stepOverBreakThenRun(false); // 継続（戻り先 bp で止まる）
      } else {
        StepCtx sc; uncoverBreakAtPc(sc); sc.stopAfter = true;
        stepping_[thread] = sc;
        setStep(thread, true);
        target_.resume();
      }
      break;
    }

    case Resume::Call:
      // 疑似呼び出し（call コマンド）の再開。PC は既に callee へ向けてあり、戻り番地トラップも仕込み済み。
      // ブレイク跨ぎ（uncoverBreakAtPc）は一切せず「素直に」再開する（stopPc_ は callee で、またぐ対象は無い）。
      setStep(thread, false);
      target_.resume();
      break;

    case Resume::Detach:
      bps_.removeAll();
      writeHwToThreads(); // デバッグレジスタも全消去
      setStep(thread, false);
      stepping_.clear(); stepOverCount_.clear(); temps_.clear(); hwRearmIds_.clear(); watchStepId_ = -1;
      target_.resume();
      { std::lock_guard<std::mutex> lk(m_); detachAck_ = true; }
      ackCv_.notify_one();
      break;

    case Resume::None:
      target_.resume();
      break;
  }
}

} // namespace ta2
