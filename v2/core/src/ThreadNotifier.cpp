#include "core/ThreadNotifier.h"

namespace ta2 {

// _pthread_start の実行時アドレスを解決する。新規 pthread は必ずこの関数を（新スレッド上で）
// 通ってからユーザの start_routine を呼ぶ。libsystem_pthread を直接狙い、見つからなければ全走査。
uint64_t ThreadNotifier::resolve() {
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

void ThreadNotifier::ensure() {
  if (!target_.isAttached()) return;
  if (!bps_.hasAnyHw()) { // HW が無ければフックは不要（ソフトはプロセス共通で効く）
    if (addr_) { if (!bps_.userAt(addr_)) bps_.removeSoft(addr_); addr_ = 0; }
    return;
  }
  if (addr_ && bps_.has(addr_)) return; // 設置済み
  uint64_t a = resolve();
  if (!a) return;                 // シンボル未解決（イメージ未整備など）。次の停止で再試行される
  if (!bps_.addSoft(a)) return;   // INT3/BRK を置く（物理層。ユーザ一覧には入れない）
  addr_ = a;
}

} // namespace ta2
