#include "ui/Terminal.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <termios.h>
#include <unistd.h>
#include <sys/ioctl.h>

#if defined(__APPLE__)
#include <Carbon/Carbon.h> // TIS 入力ソース（システムフレームワーク。依存は増やさない）
#endif

namespace ta2 {
namespace ui {

namespace {
#if defined(__APPLE__)
// TUI 起動時に一度だけ IME を半角（ASCII 可能なキーボードレイアウト）へ切り替える。日本語入力の
// まま起動してもコマンドが全角で弾かれないように。以後は固定しない（メモ入力等で全角に戻せる）。
// best-effort で、失敗・GUI セッション無しでも無視する。
void switchToAsciiInputSourceOnce() {
  TISInputSourceRef ascii = TISCopyCurrentASCIICapableKeyboardInputSource();
  if (!ascii) return;
  TISSelectInputSource(ascii);
  CFRelease(ascii);
}
#else
void switchToAsciiInputSourceOnce() {}
#endif
} // namespace
namespace {
// UTF-8 の 1 文字を取り出し、コードポイントとバイト数を返す。壊れていれば 1 バイトとして進める。
uint32_t decodeUtf8(const std::string& s, size_t i, int& len) {
  unsigned char c = (unsigned char)s[i];
  if (c < 0x80) { len = 1; return c; }
  if ((c >> 5) == 0x6 && i + 1 < s.size()) { len = 2; return ((c & 0x1f) << 6) | (s[i+1] & 0x3f); }
  if ((c >> 4) == 0xe && i + 2 < s.size()) { len = 3; return ((c & 0x0f) << 12) | ((s[i+1] & 0x3f) << 6) | (s[i+2] & 0x3f); }
  if ((c >> 3) == 0x1e && i + 3 < s.size()) { len = 4; return ((c & 0x07) << 18) | ((s[i+1] & 0x3f) << 12) | ((s[i+2] & 0x3f) << 6) | (s[i+3] & 0x3f); }
  len = 1; return c;
}
// おおまかな East-Asian Wide 判定（全角＝2 桁）。CJK・かな・全角記号・絵文字域を広めに拾う。
int cpWidth(uint32_t cp) {
  if (cp == 0) return 0;
  if ((cp >= 0x1100 && cp <= 0x115F) ||  // Hangul Jamo
      (cp >= 0x2E80 && cp <= 0x303E) ||  // CJK Radicals … 記号
      (cp >= 0x3041 && cp <= 0x33FF) ||  // かな・CJK 記号
      (cp >= 0x3400 && cp <= 0x4DBF) ||  // CJK Ext A
      (cp >= 0x4E00 && cp <= 0x9FFF) ||  // CJK 統合漢字
      (cp >= 0xA000 && cp <= 0xA4CF) ||
      (cp >= 0xAC00 && cp <= 0xD7A3) ||  // Hangul
      (cp >= 0xF900 && cp <= 0xFAFF) ||  // CJK 互換
      (cp >= 0xFE30 && cp <= 0xFE4F) ||
      (cp >= 0xFF00 && cp <= 0xFF60) ||  // 全角英数記号
      (cp >= 0xFFE0 && cp <= 0xFFE6) ||
      (cp >= 0x1F300 && cp <= 0x1FAFF) || // 絵文字
      (cp >= 0x20000 && cp <= 0x3FFFD))   // CJK Ext B+
    return 2;
  return 1;
}
// 位置 i が ANSI エスケープ（\x1b[ … 最終バイト）なら、その全長を返す。違えば 0。
size_t ansiLen(const std::string& s, size_t i) {
  if (i + 1 >= s.size() || s[i] != '\x1b' || s[i+1] != '[') return 0;
  size_t j = i + 2;
  while (j < s.size() && !((s[j] >= '@' && s[j] <= '~'))) j++;
  return (j < s.size()) ? (j - i + 1) : (s.size() - i);
}
} // namespace

int displayWidth(const std::string& s) {
  int w = 0;
  for (size_t i = 0; i < s.size();) {
    if (size_t a = ansiLen(s, i)) { i += a; continue; }
    int len = 1; uint32_t cp = decodeUtf8(s, i, len);
    w += cpWidth(cp); i += len;
  }
  return w;
}

std::string fitWidth(const std::string& s, int width) {
  if (width < 0) width = 0;
  std::string out; int w = 0; bool dirty = false; // dirty=未リセットの表示属性が立っている
  for (size_t i = 0; i < s.size();) {
    if (size_t a = ansiLen(s, i)) {
      out.append(s, i, a);                        // ANSI は幅 0 で素通し（途中では決して割らない）
      // SGR（最終バイト 'm'）だけ属性状態を追う。パラメタが空か "0" のみ＝リセット、それ以外は属性 ON。
      if (a >= 3 && s[i + a - 1] == 'm') { std::string p = s.substr(i + 2, a - 3); dirty = !(p.empty() || p == "0"); }
      i += a; continue;
    }
    int len = 1; uint32_t cp = decodeUtf8(s, i, len);
    int cw = cpWidth(cp);
    if (w + cw > width) break;                 // これ以上は入らない（全角は割らない）
    out.append(s, i, len); w += cw; i += len;
  }
  // 幅で打ち切った（または元々閉じ忘れの）行で属性が立ったままだと、右の余白と次行以降へ色・反転が
  // 漏れる。打ち切り地点で属性が立っていれば必ず閉じる。余白は既定属性で埋める（反転バー等は呼び出し側の
  // wrapAttr がこの \x1b[0m の後に属性を貼り直すので全幅表示は保たれる）。
  if (dirty) out += "\x1b[0m";
  for (; w < width; w++) out += ' ';            // 右を空白で埋める
  return out;
}

void Terminal::enter() {
  struct termios t;
  if (tcgetattr(STDIN_FILENO, &t) == 0) {
    static_assert(sizeof(struct termios) <= sizeof(saved_), "termios が saved_ に収まらない");
    memcpy(saved_, &t, sizeof(t));
    savedValid_ = true;
    struct termios raw = t;
    raw.c_lflag &= ~(ICANON | ECHO | ISIG | IEXTEN);
    raw.c_iflag &= ~(IXON | ICRNL | BRKINT | INPCK | ISTRIP);
    raw.c_oflag &= ~(OPOST);
    raw.c_cc[VMIN] = 1; raw.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSANOW, &raw);
  }
  refreshSize();
  ensureCells();
  switchToAsciiInputSourceOnce(); // 起動時だけ IME を半角へ（固定はしない）
  buf_ = "\x1b[?1049h\x1b[?25l\x1b[2J\x1b[H"; // 代替画面・カーソル非表示・全消去・原点
  flush();
  entered_ = true;
  setMouse(true); // マウス通知を既定 ON（v1 と同じ。クリックで命令フォーカス・ドラッグで選択コピー。:mouse off で端末側選択へ）
}

void Terminal::setMouse(bool on) {
  mouseOn_ = on;
  // 1000=押下/解放 1002=ボタン押下中の移動（ドラッグ） 1003=全移動（ホバー追従） 1006=SGR 拡張座標。
  buf_ += on ? "\x1b[?1000;1002;1003;1006h" : "\x1b[?1000;1002;1003;1006l";
  flush();
}

void Terminal::leave() {
  if (!entered_) return;
  if (mouseOn_) { buf_ += "\x1b[?1000;1002;1003;1006l"; mouseOn_ = false; } // マウス報告を戻す
  buf_ += "\x1b[?25h\x1b[?1049l"; // カーソル表示・通常画面へ
  flush();
  if (savedValid_) { struct termios t; memcpy(&t, saved_, sizeof(t)); tcsetattr(STDIN_FILENO, TCSANOW, &t); }
  entered_ = false;
}

void Terminal::refreshSize() {
  struct winsize ws;
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0 && ws.ws_col > 0) {
    rows_ = ws.ws_row; cols_ = ws.ws_col;
  }
}

void Terminal::ensureCells() {
  if ((int)cells_.size() != rows_) cells_.assign(rows_, std::vector<std::string>(cols_, " "));
  for (auto& r : cells_) if ((int)r.size() != cols_) r.assign(cols_, " ");
}

void Terminal::clear() { buf_ += "\x1b[2J\x1b[H"; ensureCells(); for (auto& r : cells_) std::fill(r.begin(), r.end(), std::string(" ")); }
void Terminal::clearLine(int row) {
  char b[32]; snprintf(b, sizeof(b), "\x1b[%d;1H\x1b[2K", row + 1); buf_ += b;
  ensureCells(); if (row >= 0 && row < rows_) std::fill(cells_[row].begin(), cells_[row].end(), std::string(" "));
}

void Terminal::putAt(int col, int row, const std::string& s) {
  char b[32]; snprintf(b, sizeof(b), "\x1b[%d;%dH", row + 1, col + 1);
  buf_ += b; buf_ += s; buf_ += "\x1b[K"; // 行末までクリア（残骸消し）
  // コピー用セルモデルも更新（ANSI 除去・全角 2 セル）。行末までクリア相当に残りも空白化。
  ensureCells();
  if (row < 0 || row >= rows_) return;
  int c = col;
  for (size_t i = 0; i < s.size();) {
    if (size_t a = ansiLen(s, i)) { i += a; continue; }
    int len = 1; uint32_t cp = decodeUtf8(s, i, len); int w = cpWidth(cp);
    if (c >= 0 && c < cols_) cells_[row][c] = s.substr(i, len);
    if (w == 2 && c + 1 >= 0 && c + 1 < cols_) cells_[row][c + 1] = "";
    c += (w > 0 ? w : 1); i += len;
  }
  for (; c < cols_; c++) if (c >= 0) cells_[row][c] = " "; // 行末までクリア
}

std::string Terminal::copyRegion(int r0, int c0, int r1, int c1) const {
  if (r0 > r1 || (r0 == r1 && c0 > c1)) { std::swap(r0, r1); std::swap(c0, c1); }
  std::string out;
  for (int r = r0; r <= r1 && r < (int)cells_.size(); r++) {
    if (r < 0) continue;
    int a = (r == r0) ? c0 : 0;
    int b = (r == r1) ? c1 : cols_ - 1;
    std::string line;
    for (int c = std::max(0, a); c <= b && c < cols_; c++) line += cells_[r][c];
    while (!line.empty() && line.back() == ' ') line.pop_back(); // 末尾空白を除く
    out += line; if (r < r1) out += "\n";
  }
  return out;
}

void Terminal::setSelection(int r0, int c0, int r1, int c1, bool rect) {
  selActive_ = true; selRect_ = rect; selR0_ = r0; selC0_ = c0; selR1_ = r1; selC1_ = c1;
}
void Terminal::clearSelection() { selActive_ = false; selRect_ = false; }

// 選択範囲の行 r の列範囲 [a,b] を返す。矩形は各行とも [min,max] の列範囲、読み順は
// 先頭行 c0..末尾／中間行は全体／末尾行 0..c1。r0<=r1 で呼ぶこと。
void Terminal::selRowSpan(int r, int r0, int c0, int r1, int c1, int& a, int& b) const {
  if (selRect_) { a = std::min(c0, c1); b = std::max(c0, c1); }
  else { a = (r == r0) ? c0 : 0; b = (r == r1) ? c1 : cols_ - 1; }
  a = std::max(0, a); b = std::min(cols_ - 1, b);
}

// 選択セルを反転（\x1b[7m）で重ねる。全角の継続セル ("") は飛ばす（直前の 2 桁グリフが両列を覆う）。
// 毎フレーム putAt が通常表示で上書きするので、解除後は自然に消える。
void Terminal::drawSelectionOverlay() {
  if (!selActive_ || cells_.empty()) return;
  int r0 = selR0_, c0 = selC0_, r1 = selR1_, c1 = selC1_;
  if (r0 > r1 || (r0 == r1 && c0 > c1)) { std::swap(r0, r1); std::swap(c0, c1); }
  for (int r = std::max(0, r0); r <= r1 && r < rows_ && r < (int)cells_.size(); r++) {
    int a, b; selRowSpan(r, r0, c0, r1, c1, a, b);
    for (int c = a; c <= b && c < (int)cells_[r].size(); c++) {
      const std::string& g = cells_[r][c];
      if (g.empty()) continue; // 全角の継続セル
      char pos[32]; snprintf(pos, sizeof(pos), "\x1b[%d;%dH", r + 1, c + 1);
      buf_ += pos; buf_ += "\x1b[7m"; buf_ += g; buf_ += "\x1b[0m";
    }
  }
}

std::string Terminal::copySelection() const {
  if (!selActive_ || cells_.empty()) return "";
  int r0 = selR0_, c0 = selC0_, r1 = selR1_, c1 = selC1_;
  if (r0 > r1 || (r0 == r1 && c0 > c1)) { std::swap(r0, r1); std::swap(c0, c1); }
  std::string out;
  for (int r = std::max(0, r0); r <= r1 && r < (int)cells_.size(); r++) {
    int a, b; selRowSpan(r, r0, c0, r1, c1, a, b);
    std::string line;
    for (int c = a; c <= b && c < (int)cells_[r].size(); c++) line += cells_[r][c];
    while (!line.empty() && line.back() == ' ') line.pop_back(); // 末尾空白を除く
    out += line; if (r < r1) out += "\n";
  }
  return out;
}

void Terminal::setHover(int row, int c0, int c1) {
  hoverActive_ = true; hoverRow_ = row; hoverC0_ = c0; hoverC1_ = c1;
}
void Terminal::clearHover() { hoverActive_ = false; }

// (r,c) が現在の選択範囲内か。drawSelectionOverlay と同じ境界（読み順/矩形）で判定する。
bool Terminal::cellInSelection(int r, int c) const {
  if (!selActive_) return false;
  int r0 = selR0_, c0 = selC0_, r1 = selR1_, c1 = selC1_;
  if (r0 > r1 || (r0 == r1 && c0 > c1)) { std::swap(r0, r1); std::swap(c0, c1); }
  if (r < r0 || r > r1) return false;
  int a, b; selRowSpan(r, r0, c0, r1, c1, a, b);
  return c >= a && c <= b;
}

// ホバー語へ下線（\x1b[4m）を重ねる。選択（反転）と重なるセルは反転＋下線の両方を出して両立させる。
// selection → hover の順で flush するので、重なりは最後のこの emit で反転＋下線に上書きされる。
void Terminal::drawHoverOverlay() {
  if (!hoverActive_ || cells_.empty()) return;
  int r = hoverRow_; if (r < 0 || r >= rows_ || r >= (int)cells_.size()) return;
  int a = std::max(0, hoverC0_), b = std::min(cols_ - 1, hoverC1_);
  for (int c = a; c <= b && c < (int)cells_[r].size(); c++) {
    const std::string& g = cells_[r][c];
    if (g.empty()) continue; // 全角の継続セル
    char pos[32]; snprintf(pos, sizeof(pos), "\x1b[%d;%dH", r + 1, c + 1);
    buf_ += pos; buf_ += cellInSelection(r, c) ? "\x1b[7m\x1b[4m" : "\x1b[4m"; buf_ += g; buf_ += "\x1b[0m";
  }
}

// (row,col) 直下の識別子語を取り出す。識別子文字は [A-Za-z0-9_$.@]（シンボル/修飾名向け）。
std::string Terminal::wordAt(int row, int col, int& c0, int& c1) const {
  c0 = 1; c1 = 0; // 既定は空（c0>c1）
  if (row < 0 || row >= (int)cells_.size()) return "";
  const auto& line = cells_[row];
  if (col < 0 || col >= (int)line.size()) return "";
  auto isIdent = [](const std::string& g) {
    if (g.size() != 1) return false; // ASCII 1 バイトのみ（全角は語に含めない）
    char ch = g[0];
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
           (ch >= '0' && ch <= '9') || ch == '_' || ch == '$' || ch == '.' || ch == '@';
  };
  if (!isIdent(line[col])) return "";
  int a = col, b = col;
  while (a > 0 && isIdent(line[a - 1])) a--;
  while (b + 1 < (int)line.size() && isIdent(line[b + 1])) b++;
  std::string w;
  for (int c = a; c <= b; c++) w += line[c];
  c0 = a; c1 = b;
  return w;
}

void Terminal::flush() {
  if (selActive_) drawSelectionOverlay(); // 選択中はこのフレームの最後に反転を重ねる
  if (hoverActive_) drawHoverOverlay();   // ホバー語へ下線を重ねる
  if (!buf_.empty()) { ssize_t n = write(STDOUT_FILENO, buf_.data(), buf_.size()); (void)n; buf_.clear(); }
}

} // namespace ui
} // namespace ta2
