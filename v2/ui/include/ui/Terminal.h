#pragma once

// L3 Presentation（ta2ui）: 端末制御（raw モード・代替画面・サイズ・位置指定描画）と表示幅ユーティリティ。
// v1 main.cpp 内の Terminal / layout を v2 用に最小構成で起こしたもの。ANSI を直接扱い、全角（CJK）は
// 2 桁として数える。フレームごとに putAt で 1 本のバッファへ積み、flush で一括出力する（ちらつき防止）。
#include <string>
#include <vector>

namespace ta2 {
namespace ui {

// 表示幅（半角=1 / 全角=2）。ANSI エスケープ（\x1b[...m / K / H）は 0 幅として数えない。
int displayWidth(const std::string& s);
// 表示幅ちょうど width 桁に切り詰め or 空白で右詰めする（ANSI はそのまま残す）。全角境界で割らない。
std::string fitWidth(const std::string& s, int width);

class Terminal {
public:
  // 代替画面に入り raw モードへ（カーソル非表示・画面消去）。元の termios を控える。
  void enter();
  // 元の画面・termios に戻す（カーソル表示）。
  void leave();
  bool entered() const { return entered_; }

  int rows() const { return rows_; }
  int cols() const { return cols_; }
  void refreshSize(); // TIOCGWINSZ でサイズ更新（SIGWINCH 後に呼ぶ）

  void clear();                                             // 画面全消去をバッファへ
  void clearLine(int row);                                 // 1 行消去をバッファへ
  void putAt(int col, int row, const std::string& s);      // 位置指定でバッファへ
  void flush();                                            // バッファを端末へ一括出力

  // マウス報告（SGR 1006＋ボタン 1000＋ドラッグ 1002）の ON/OFF。OFF で端末側の選択に戻す。
  void setMouse(bool on);
  bool mouseOn() const { return mouseOn_; }

  // マウス選択コピー用: 描画した素テキスト（ANSI 除去）から行 r0..r1 の範囲を取り出す。
  // r0==r1 は c0..c1、複数行は先頭行 c0..末尾／中間行全体／末尾行 0..c1。末尾空白は除く。
  std::string copyRegion(int r0, int c0, int r1, int c1) const;

  // マウス選択のハイライト。設定すると以後の flush で該当セルを反転表示する。
  // rect=false は読み順（copyRegion と同じ境界）、rect=true は矩形（各行で列範囲 [c0,c1] を適用）。
  // ドラッグ中に始点→現在点で呼び、確定/取消時に clearSelection() で消す。
  void setSelection(int r0, int c0, int r1, int c1, bool rect = false);
  void clearSelection();
  bool hasSelection() const { return selActive_; }
  // いま選択中の範囲のテキスト（読み順/矩形に従う。末尾空白は各行で除く）。cells_ から取り出す。
  std::string copySelection() const;

  // ホバー下線: (row, c0..c1) のセルを以後の flush で下線表示する。clearHover で消す。
  void setHover(int row, int c0, int c1);
  void clearHover();
  bool hasHover() const { return hoverActive_; }
  // 描画済みセルから (row,col) 直下の識別子語（[A-Za-z0-9_$.@]）を取り出し、列範囲 c0..c1 も返す。
  // 識別子でなければ空文字を返す（c0>c1）。行構造に依らずどの枠でも使える。
  std::string wordAt(int row, int col, int& c0, int& c1) const;

private:
  bool entered_ = false;
  bool mouseOn_ = false;
  int rows_ = 24, cols_ = 80;
  std::string buf_;
  std::vector<std::vector<std::string>> cells_; // [row][col]=1 セルの UTF-8（全角は次セル ""）。コピー用
  bool selActive_ = false;                       // 選択ハイライト中か
  bool selRect_ = false;                         // true=矩形選択（各行で列 [c0,c1]）／false=読み順
  int selR0_ = 0, selC0_ = 0, selR1_ = 0, selC1_ = 0; // 選択範囲（画面座標 0 始まり）
  bool hoverActive_ = false;                     // ホバー下線中か
  int hoverRow_ = 0, hoverC0_ = 0, hoverC1_ = 0; // 下線する語の位置（1 行・列範囲）
  void drawSelectionOverlay();                   // flush 直前に選択セルを反転でバッファへ重ねる
  void drawHoverOverlay();                       // flush 直前にホバー語へ下線を重ねる（選択と重なるセルは反転＋下線）
  void selRowSpan(int r, int r0, int c0, int r1, int c1, int& a, int& b) const; // 行 r の選択列範囲
  bool cellInSelection(int r, int c) const;      // (r,c) が現在の選択範囲内か（下線と反転の両立判定）
  void ensureCells();
  // 元 termios をバイト列で控える（.cpp で struct termios に復元）。macOS の termios は 72 バイト。
  unsigned char saved_[128] = {0};
  bool savedValid_ = false;
};

} // namespace ui
} // namespace ta2
