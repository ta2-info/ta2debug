#pragma once

// L1 Core（ta2core）: 新スレッド生成の追従フック。由来は v1 Session::ensureThreadNotifier /
// threadNotifyAddr_ / stopIsThreadStart_ の判定（HW ブレイク対応）。
// デバッグレジスタ（HW 実行ブレイク/ウォッチ）はスレッド単位なので、設定後に生まれた新スレッドには
// 自動では乗らない。pthread の新スレッド入口 _pthread_start（新スレッド上でユーザ関数を呼ぶ直前に
// 必ず通る）へ内部ソフトブレイクを 1 本置き、そこへの命中を「内部停止」として識別できるようにする。
// HW ブレイク/ウォッチが 1 本でもあるときだけ張る（無ければソフトのみ＝プロセス共通で効くので不要）。
// 命中後の扱い（新スレッドへ HW 貼り直し + 即 cont）は上位（L2 StopProcessor / Debugger）の仕事。
#include <cstdint>

#include "core/Breakpoints.h"
#include "core/ImageList.h"
#include "core/Symbols.h"
#include "platform/Target.h"

namespace ta2 {

class ThreadNotifier {
public:
  ThreadNotifier(Target& target, Breakpoints& bps, ImageList& images, Symbols& symbols)
    : target_(target), bps_(bps), images_(images), symbols_(symbols) {}

  // HW ブレイク/ウォッチの有無に合わせてフックを張る/外す。あれば _pthread_start に内部ソフトブレイク
  // （物理層のみ。ユーザ一覧には入れない）を置き、無ければ外す。停止中（タスク suspend 済み）に呼ぶこと。
  // 冪等。シンボル未解決なら何もしない（次の停止で再試行される）。
  void ensure();

  // addr が設置済みのフックか。Stepper が例外スレッドから呼んで内部停止を見分ける
  // （同じアドレスにユーザブレイクがある場合の優先は Stepper 側で判定する）。
  bool isNotifierAddr(uint64_t addr) const { return addr_ != 0 && addr == addr_; }
  uint64_t address() const { return addr_; }

  // detach 時: 次の起動 / アタッチで張り直すため、覚えたアドレスを忘れる
  // （物理ブレイクは Breakpoints::removeAll が外す）。
  void reset() { addr_ = 0; }

private:
  // _pthread_start の実行時アドレスを解決（libsystem_pthread 優先、無ければ全イメージ走査）。0=不明。
  uint64_t resolve();

  Target& target_;
  Breakpoints& bps_;
  ImageList& images_;
  Symbols& symbols_;
  uint64_t addr_ = 0; // フックのアドレス（内部キャッチポイント）。0=未設置
};

} // namespace ta2
