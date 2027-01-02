// L3 Presentation: ta2tui — 対話 TUI 正面。v1 の TUI を v2 ヘッドレス Debugger の上へ写した第一カット。
// エンジンは threaded=true（専用スレッドが受信箱を処理）。イベントは IEventSink で来る（エンジンスレッド）
// ので self-pipe でメインスレッドを起こし、メインは Debugger のクエリを引き直して再描画する。入力は
// 同じ poll で拾う。描画は Terminal（代替画面・raw）＋ TextReport。コマンド解釈は CommandInterpreter(Tui)。
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>

#include "engine/CommandInterpreter.h"
#include "engine/Debugger.h"
#include "engine/Event.h"
#include "core/SymbolRef.h" // formatDescribe（ヘッダの @where 表示）
#include "i18n/Translator.h"
#include "ui/Terminal.h"
#include "ui/TextReport.h"

using namespace ta2;
using namespace ta2::engine;

namespace {

int g_wakePipe[2] = {-1, -1}; // エンジンイベント／SIGWINCH でメインの poll を起こす
void wake() { if (g_wakePipe[1] >= 0) { char c = 'x'; ssize_t n = write(g_wakePipe[1], &c, 1); (void)n; } }
void onWinch(int) { wake(); }

// エンジンイベントを受けてメインを起こす。結果メッセージ・停止/終了・通知を溜める（排他）。
struct TuiSink : IEventSink {
  std::mutex mu;
  std::vector<std::pair<RequestId, CommandResult>> finished;
  std::vector<Msg> notices;
  bool exited = false, justStopped = false;

  void onEvent(const DebugEvent& ev) override {
    {
      std::lock_guard<std::mutex> lk(mu);
      if (auto e = std::get_if<ev::CommandFinished>(&ev)) finished.push_back({e->request, e->result});
      else if (auto n = std::get_if<ev::Notice>(&ev)) notices.push_back(n->message);
      else if (std::get_if<ev::TargetExited>(&ev)) exited = true;
      else if (std::get_if<ev::Stopped>(&ev)) justStopped = true;
      // StateChanged / BreakpointsChanged / ImagesChanged / Progress は再クエリで拾う
    }
    wake();
  }
};

class TuiApp {
public:
  TuiApp() : dbg_(EngineOptions::interactive()), tr_(loadCatalog(detectLocaleLang()), detectLocaleLang()),
             interp_(dbg_), report_(tr_, dbg_, "ta2tui") {
    sub_ = dbg_.subscribe(&sink_);
    // autocmd（dylib ロード時の .ta2cmd）を任意コマンドとして適用: parseOnly で捕獲し execInline で同期実行。
    // threaded=true だがエンジンスレッドの停止処理内から呼ばれ、parseOnly/execInline はロックを取らない。
    dbg_.setAutocmdHook([this](const std::string& line) -> bool {
      ParsedCommand p = interp_.parseOnly(line, FrontEndKind::Batch);
      if (!p.ok || !p.hasCommand) return false; // 解釈不可／表示専用コマンドは適用対象外
      return dbg_.execInline(p.command);
    });
  }
  ~TuiApp() { dbg_.unsubscribe(sub_); }
  void setAutocmd(bool on) { dbg_.setAutocmd(on); } // --no-autocmd 用

  int run(const std::vector<std::string>& initial) {
    term_.enter();
    for (const auto& l : initial) runLine(l);
    render();
    while (!quit_) {
      struct pollfd fds[2] = {{STDIN_FILENO, POLLIN, 0}, {g_wakePipe[0], POLLIN, 0}};
      int r = poll(fds, 2, 300);
      if (r < 0) { if (errno == EINTR) continue; break; }
      if (fds[1].revents & POLLIN) { char b[256]; while (read(g_wakePipe[0], b, sizeof(b)) > 0) {} }
      if (fds[0].revents & POLLIN) readKeys();
      drainEvents();
      term_.refreshSize();
      render();
    }
    term_.leave();
    return 0;
  }

private:
  // ---- 入力 ----
  void readKeys() {
    int fl = fcntl(STDIN_FILENO, F_GETFL, 0);
    fcntl(STDIN_FILENO, F_SETFL, fl | O_NONBLOCK);
    std::string in; char b[512]; ssize_t n;
    while ((n = read(STDIN_FILENO, b, sizeof(b))) > 0) in.append(b, n);
    fcntl(STDIN_FILENO, F_SETFL, fl);
    for (size_t i = 0; i < in.size();) {
      if (in[i] == 0x1b && i + 2 < in.size() && in[i+1] == '[') {
        char c = in[i+2];
        if (c == 'A') { key(KeyUp); i += 3; continue; }
        if (c == 'B') { key(KeyDown); i += 3; continue; }
        if (c == 'C') { key(KeyRight); i += 3; continue; }
        if (c == 'D') { key(KeyLeft); i += 3; continue; }
        if (c == '<') { // SGR マウス: \x1b[<b;x;y(M|m)
          size_t j = i + 3; int b = 0, mx = 0, my = 0; auto num = [&](int& v){ v = 0; while (j < in.size() && in[j] >= '0' && in[j] <= '9') v = v*10 + (in[j++]-'0'); };
          num(b); if (j < in.size() && in[j]==';') j++; num(mx); if (j < in.size() && in[j]==';') j++; num(my);
          char tail = (j < in.size()) ? in[j] : 'M'; j++;
          int mcol = mx - 1, mrow = my - 1, mmods = b & 0x1c; // bit2=Shift(4) bit3=Option(8) bit4=Ctrl(16)
          if (tail == 'M' && (b & 0x40)) onWheel((b & 1) ? +1 : -1, mrow);        // ホイール（64=上/65=下）
          else if (tail == 'M' && (b & 0x20) && (b & 0x3) == 3) onHover(mcol, mrow); // ホバー（ボタンなし移動）
          else if (tail == 'M' && (b & 0x20)) mouseDrag(mcol, mrow);              // ドラッグ（ボタン保持移動）
          else if (tail == 'M' && (b & 0x3) == 0) mouseDown(mcol, mrow, mmods);   // 左押下
          else if (tail == 'm') mouseUp(mcol, mrow, mmods);                       // 離す
          i = j; continue;
        }
      }
      if (in[i] == 0x1b) { key(KeyEsc); i++; continue; }
      key((unsigned char)in[i]); i++;
    }
  }

  enum { KeyUp = 0x1000, KeyDown, KeyLeft, KeyRight, KeyEsc = 0x1b };

  // マウス左押下: 選択開始を記録（離すときにドラッグなら範囲コピー、無ければ行フォーカス）。
  // mods は押下時の修飾（bit2=Shift / bit3=Option / bit4=Ctrl）。Option 押下なら以降のドラッグは矩形選択。
  void mouseDown(int col, int row, int mods) { selecting_ = true; selMoved_ = false; downMods_ = mods;
    selR0_ = selR1_ = row; selC0_ = selC1_ = col;
    if (!(mods & (4 | 8))) term_.clearSelection(); } // Shift/Option 押下時は既存の選択を残す（クリックで評価対象に）。ドラッグすれば上書きされる
  void mouseDrag(int col, int row) { if (!selecting_) return; selR1_ = row; selC1_ = col; selMoved_ = true;
    term_.setSelection(selR0_, selC0_, selR1_, selC1_, (downMods_ & 8) != 0); } // Option ドラッグ=矩形
  // ホバー: ポインタ直下の識別子語に下線を引き、ステータスへシンボル情報を出す。
  // 重い name→addr 全走査は呼ばない（軽い describe(addr) 逆引きと、逆アセ行の解決済み分岐先のみ使用）。
  void onHover(int col, int row) {
    // 最下段（ステータス/コマンド行）ではプレビューを出さない。ここは :p 等の結果が出る場所で、
    // hoverStatus_ は描画優先なので、結果へマウスを運ぶとプレビューに奪われてコピーできなくなる。
    // この行に来たらホバーを解除して status_（結果）を温存し、クリック/ドラッグでコピーできるようにする。
    if (dbg_.state() != RunState::Stopped || mode_ != Mode::Normal || !overlay_.empty() || cmdMode_ ||
        row >= term_.rows() - 1) {
      if (term_.hasHover()) { term_.clearHover(); hoverStatus_.clear(); hoverRow_ = -1; }
      return;
    }
    int c0, c1; std::string w = term_.wordAt(row, col, c0, c1);
    if (w.empty()) { if (term_.hasHover()) { term_.clearHover(); hoverStatus_.clear(); hoverRow_ = -1; } return; }
    if (term_.hasHover() && row == hoverRow_ && c0 == hoverC0_ && c1 == hoverC1_) return; // 同じ語＝再計算しない
    hoverRow_ = row; hoverC0_ = c0; hoverC1_ = c1;
    term_.setHover(row, c0, c1);
    hoverStatus_ = w;
    auto sym = rowSymAddr_.find(row); // この逆アセ行に解決済みの分岐先（call/jmp の飛び先）があれば優先
    if (inDisasmCols(col) && sym != rowSymAddr_.end()) { // 右のレジスタ列ホバーは逆アセ注釈を出さない
      char hx[20]; snprintf(hx, sizeof(hx), "0x%llx", (unsigned long long)sym->second);
      std::string d = formatDescribe(dbg_.describe(sym->second));
      hoverStatus_ = w + "  →  " + std::string(hx) + (d.empty() ? "" : ("  " + d));
    } else if (inDisasmCols(col)) {
      auto la = rowAddr_.find(row); // それ以外の逆アセ行は、その命令の所在（関数+オフセット）を併記
      if (la != rowAddr_.end()) {
        std::string d = formatDescribe(dbg_.describe(la->second));
        if (!d.empty()) hoverStatus_ = w + "  @ " + d;
      }
    }
  }

  // ホイール: dir=+1 下 / -1 上。ポインタ下の枠（またはモード）を 1 ノッチ 3 行ぶんスクロール。
  void onWheel(int dir, int mrow) {
    int step = 3;
    if (mode_ == Mode::Picker) { int n = (int)pickFiltered().size(); pickSel_ = std::max(0, std::min(n - 1, pickSel_ + dir * step)); pickHScroll_ = 0; return; }
    if (mode_ == Mode::BpEdit) { int n = (int)bpe_.size(); bpeSel_ = std::max(0, std::min(n - 1, bpeSel_ + dir * step)); return; }
    if (mode_ == Mode::Syms)   { int n = (int)symsHits_.size(); symsSel_ = std::max(0, std::min(n - 1, symsSel_ + dir * step)); return; }
    if (!overlay_.empty()) { int avail = term_.rows() - 2; int maxTop = std::max(0, (int)overlay_.size() - avail);
      overlayTop_ = std::max(0, std::min(maxTop, overlayTop_ + dir * step)); return; }
    if (dbg_.state() != RunState::Stopped) return;
    if (bPaneA_ >= 0 && mrow >= bPaneA_ && mrow < bPaneB_) { btTop_ += dir * step; if (btTop_ < 0) btTop_ = 0; return; } // backtrace 枠（上限は render でクランプ）
    if (tPaneA_ >= 0 && mrow >= tPaneA_ && mrow < tPaneB_) { for (int k = 0; k < step; k++) threadSelMove(dir); return; } // スレッド枠
    // 既定: 逆アセンブル枠（枠外でも）。カーソルを step 命令ぶん移動（表示はカーソルに追従）。
    for (int k = 0; k < step; k++) moveCursor(dir);
  }
  void mouseUp(int col, int row, int mods) {
    if (!selecting_) return; selecting_ = false;
    if (!selMoved_) { // ドラッグ無し＝クリック（押下＋解放の修飾を合成）
      if (cmdMode_ && row == term_.rows() - 1) { // コマンド入力行クリック→テキストカーソルをその桁へ（先頭 ":" は col0）
        int idx = col - 1; if (idx < 0) idx = 0; if (idx > (int)cmdline_.size()) idx = (int)cmdline_.size();
        cmdCursor_ = idx; return;
      }
      onDisasmClick(row, col, downMods_ | mods); return;
    }
    selR1_ = row; selC1_ = col;
    term_.setSelection(selR0_, selC0_, selR1_, selC1_, (downMods_ & 8) != 0); // 確定後も範囲を見せたまま（次の押下で消える）
    std::string sel = term_.copySelection();
    if (!sel.empty()) { if (FILE* pb = popen("/usr/bin/pbcopy", "w")) { fwrite(sel.data(), 1, sel.size(), pb); pclose(pb);
      status_ = tr_.tr(Msg::of(MsgId::UiCopied).num("n", (int64_t)sel.size())); } }
  }

  // この画面行に紐づくアドレスを返す（逆アセ命令行＝rowAddr_ / backtrace フレーム行＝rowFrameAddr_）。
  bool rowAddress(int row, int col, uint64_t& out) const {
    if (inDisasmCols(col)) { auto it = rowAddr_.find(row); if (it != rowAddr_.end()) { out = it->second; return true; } } // 逆アセ命令行（右のレジスタ列クリックは除外）
    auto ft = rowFrameAddr_.find(row); if (ft != rowFrameAddr_.end()) { out = ft->second; return true; } // backtrace は下段全幅なので列ゲート不要
    return false;
  }

  // クリック（修飾で分岐）。対象は逆アセ命令行と backtrace フレーム行（いずれもアドレスを持つ）:
  //   無修飾 … カーソル下（下線中）の語をコピー。同一行 400ms 以内の再クリック＝ダブルクリックは bp トグル。
  //   Shift  … その行（逆アセ call 行なら呼び出し先）にブレイクをトグル。
  //   Option … その行（逆アセ call 行なら呼び出し先）へジャンプ（カーソルを移動）。
  void onDisasmClick(int row, int col, int mods) {
    if (!(mode_ == Mode::Normal && overlay_.empty() && !cmdMode_)) return;
    if (dbg_.state() != RunState::Stopped) return;
    if (mods & (4 | 8)) {
      // 範囲選択がある状態の Shift/Option クリックは、選択テキストを式として評価対象にする
      // （例: "start+0x1ce" を選択 → その式へジャンプ／ブレイク）。アドレス行に限らない。
      if (term_.hasSelection()) {
        std::string expr = selectionExpr();
        term_.clearSelection();
        if (!expr.empty()) {
          if (mods & 8) { // Option: 式を評価してジャンプ
            uint64_t v = 0;
            if (dbg_.evalExpr(expr, v)) {
              cursor_ = v; dTop_ = v; dTrail_.clear(); // ジャンプ: カーソルを表示先頭に（追従解除）
              std::string d = formatDescribe(dbg_.describe(v));
              status_ = tr_.tr(Msg::of(MsgId::UiMouseJump).str("where", d.empty() ? (expr + " = " + fmtHex(v)) : (expr + "  " + d)));
            } else status_ = tr_.tr(Msg::of(MsgId::UiMouseEvalFailed).str("expr", expr));
          } else {        // Shift: 式にブレイク（:b と同じ経路。非同期・未ロード名は予約）
            runLine("b " + expr);
          }
          return;
        }
      }
      // 選択が無ければ従来どおり行アドレスが対象（逆アセ命令 / backtrace フレーム）
      uint64_t lineAddr = 0; if (!rowAddress(row, col, lineAddr)) return;
      auto st = rowSymAddr_.find(row);
      uint64_t symAddr = (st != rowSymAddr_.end()) ? st->second : lineAddr; // 逆アセ call 行なら呼び出し先、他は行自身
      if (mods & 8) { // Option: ジャンプ（追従解除してそのアドレスへ）
        cursor_ = symAddr; dTop_ = symAddr; dTrail_.clear(); // カーソルを表示先頭に
        auto d = rowSymDesc_.find(row);
        std::string where = (d != rowSymDesc_.end() && !d->second.empty()) ? d->second : formatDescribe(dbg_.describe(symAddr));
        if (where.empty()) where = fmtHex(symAddr);
        status_ = tr_.tr(Msg::of(MsgId::UiMouseJump).str("where", where));
      } else {       // Shift: ブレイクをトグル（表示は動かさない）
        dbg_.post(cmd::ToggleBreakpointAt{symAddr});
      }
      return;
    }
    // 無修飾: ダブルクリックはその行（逆アセ/フレーム）にブレイクをトグル。シングルはカーソル下の語をコピー。
    auto now = std::chrono::steady_clock::now();
    bool dbl = (row == lastClickRow_) &&
               std::chrono::duration_cast<std::chrono::milliseconds>(now - lastClickAt_).count() < 400;
    lastClickAt_ = now; lastClickRow_ = row;
    if (dbl) {
      lastClickRow_ = -1;
      uint64_t a = 0; if (rowAddress(row, col, a)) dbg_.post(cmd::ToggleBreakpointAt{a});
      return;
    }
    // シングルクリック: カーソル直下（＝下線中）の語をクリップボードへ。どの枠でも可。
    int c0, c1; std::string w = term_.wordAt(row, col, c0, c1);
    if (!w.empty()) {
      term_.setHover(row, c0, c1); hoverRow_ = row; hoverC0_ = c0; hoverC1_ = c1; // コピー対象を下線で示す
      hoverStatus_.clear(); // ステータスは「コピーしました」を見せる（hoverStatus_ は描画優先なので消す）
      if (FILE* pb = popen("/usr/bin/pbcopy", "w")) { fwrite(w.data(), 1, w.size(), pb); pclose(pb);
        status_ = tr_.tr(Msg::of(MsgId::UiCopied).num("n", (int64_t)w.size())); }
    }
  }
  static std::string fmtHex(uint64_t a) { char b[24]; snprintf(b, sizeof(b), "0x%llx", (unsigned long long)a); return b; }
  // 現在の選択テキストを式 1 本に整える。先頭行のみ・前後空白除去に加え、2 個以上連続する空白で切る。
  // backtrace 行は式と注記（"start+0x1ce  ← [sp] から復元" 等）を 2 空白で区切るので、注記ごと
  // 過剰選択しても式だけを取り出せる（1 空白は式の一部＝"a + b" を壊さない）。
  std::string selectionExpr() {
    std::string s = term_.copySelection();
    size_t nl = s.find('\n'); if (nl != std::string::npos) s = s.substr(0, nl);
    size_t a = s.find_first_not_of(" \t"); if (a == std::string::npos) return "";
    s = s.substr(a);                                     // 先頭空白を落としてから
    size_t dbl = s.find("  "); if (dbl != std::string::npos) s = s.substr(0, dbl); // 2+ 空白＝注記境界で切る
    size_t b = s.find_last_not_of(" \t"); if (b != std::string::npos) s = s.substr(0, b + 1);
    return s;
  }

  void key(int c) {
    // Ctrl+C は最優先。実行中なら、オーバーレイ表示中・コマンド入力中・ピッカ等どの表示状態でも
    // 対象を割り込み停止する（下の分岐に入ると overlayKey/cmdKey 等に吸われて無反応になるため先に処理）。
    if (c == 3 && dbg_.state() == RunState::Running) {
      dbg_.interrupt(); status_ = tr_.tr(Msg::of(MsgId::UiInterrupting));
      return;
    }
    if (term_.hasHover()) { term_.clearHover(); hoverStatus_.clear(); hoverRow_ = -1; } // キー操作でホバー下線は消す
    if (mode_ == Mode::Picker) { pickerKey(c); return; }
    if (mode_ == Mode::BpEdit) { bpEditKey(c); return; }
    if (mode_ == Mode::Syms) { symsKey(c); return; }
    if (!overlay_.empty()) { overlayKey(c); return; }
    if (cmdMode_) { cmdKey(c); return; }
    switch (c) {
      case ':': cmdMode_ = true; cmdline_.clear(); cmdCursor_ = 0; status_.clear(); break;
      case 'q': quit_ = true; break;
      // TUI では継続・ステップは単一キー（c/s/n はコマンド表で BatchOnly）。エンジンへ直接 post する。
      case 's': if (dbg_.state() == RunState::Stopped) { cursor_ = 0; dTop_ = 0; dTrail_.clear(); dbg_.post(cmd::StepInto{}); } break;
      case 'n': if (dbg_.state() == RunState::Stopped) { cursor_ = 0; dTop_ = 0; dTrail_.clear(); dbg_.post(cmd::StepOver{}); } break;
      case 'N': if (dbg_.state() == RunState::Stopped) { cursor_ = 0; dTop_ = 0; dTrail_.clear(); cmd::StepOver s; s.hw = true; dbg_.post(s); } break; // Shift+N: HW ブレイクで step-over（nh）
      case 'c': if (dbg_.state() == RunState::Stopped) { cursor_ = 0; dTop_ = 0; dTrail_.clear(); status_.clear(); dbg_.post(cmd::Continue{}); } break;
      case 'r': runLine("reg"); break;
      case 'a': if (dbg_.state() == RunState::Stopped) { cursor_ = 0; dTop_ = 0; dTrail_.clear(); status_.clear(); runLine("auto"); } break; // auto（call/syscall/ret の出入りで自動停止しながら継続）
      case 'l': layout_ = (layout_ + 1) % 4; status_ = tr_.tr(Msg::of(MsgId::UiLayoutChanged).num("n", layout_ + 1)); break;
      case 'L': layout_ = (layout_ + 3) % 4; status_ = tr_.tr(Msg::of(MsgId::UiLayoutChanged).num("n", layout_ + 1)); break; // 逆回し
      case '1': case '2': case '3': case '4': // 数字で直接レイアウト選択（1〜4 = layout 0〜3）
        layout_ = c - '1'; status_ = tr_.tr(Msg::of(MsgId::UiLayoutChanged).num("n", layout_ + 1)); break;
      case 'd': showBytes_ = !showBytes_; status_ = tr_.tr(Msg::of(showBytes_ ? MsgId::UiBytesShown : MsgId::UiBytesHidden)); break; // 逆アセンブル行の生バイト列トグル
      case 'b': { uint64_t a = cursor_ ? cursor_ : dbg_.stopInfo().pc; if (a) dbg_.post(cmd::ToggleBreakpointAt{a}); break; } // カーソル/PC にブレイク
      case 'm': { // カーソル/PC にユーザ注釈を登録・編集（未登録なら func<16進> で登録、登録済みなら編集行を開く）
        if (dbg_.state() != RunState::Stopped || !dbg_.attached()) break;
        uint64_t a = cursor_ ? cursor_ : dbg_.stopInfo().pc; if (!a) break;
        RequestId req = dbg_.post(cmd::AutoAnnotate{a});
        UiAction ua; ua.kind = UiAction::EditAnnotation; pending_[req] = ua; // 完了後に編集行を開くためのフォローアップ
        break; }
      case '\t': { // 表示中の枠を Tab で巡回（逆アセ → スレッド枠（複数時）→ backtrace 枠 → …）
        auto th = dbg_.threads();
        std::vector<Focus> order = { Focus::Disasm };
        if (th.size() > 1 && layout_ != 2) order.push_back(Focus::Threads); // スレッド枠は複数スレッド時のみ
        if (layout_ != 2) order.push_back(Focus::Backtrace);                 // backtrace 枠（レイアウト 2 は逆アセのみ）
        if (order.size() <= 1) { status_ = tr_.tr(Msg::of(MsgId::UiTabNoPane)); break; } // 巡回先なし（押下が効いたと分かるよう案内）
        int idx = 0; for (int i = 0; i < (int)order.size(); i++) if (order[i] == focus_) { idx = i; break; }
        focus_ = order[(idx + 1) % order.size()];
        if (focus_ == Focus::Threads) for (int i = 0; i < (int)th.size(); i++) // 選択を表示中スレッドへ合わせる
          if ((viewThread_ == 0 && th[i].isStopThread) || th[i].id == viewThread_) { threadSel_ = i; break; }
        if (focus_ == Focus::Backtrace) btTop_ = 0; // 先頭（最内フレーム）から
        break; }
      case KeyEsc: if (dbg_.job().showing) { dbg_.cancel(); status_ = tr_.tr(Msg::of(MsgId::UiSearchCancelled)); } break;
      case KeyUp:
        if (focus_ == Focus::Threads) threadSelMove(-1);
        else if (focus_ == Focus::Backtrace) { if (btTop_ > 0) btTop_--; } // backtrace を 1 行上へ
        else if (dbg_.state() == RunState::Stopped) moveCursor(-1); // 逆アセ: カーソルを 1 命令上へ（必要なら表示が追従）
        break;
      case KeyDown:
        if (focus_ == Focus::Threads) threadSelMove(+1);
        else if (focus_ == Focus::Backtrace) btTop_++; // backtrace を 1 行下へ（上限は renderBacktrace でクランプ）
        else if (dbg_.state() == RunState::Stopped) moveCursor(+1); // 逆アセ: カーソルを 1 命令下へ
        break;
      case 0x06: pageScroll(+1); break; // Ctrl+F: フォーカス枠を 1 ページ進める
      case 0x02: pageScroll(-1); break; // Ctrl+B: フォーカス枠を 1 ページ戻す
      // Ctrl+C（0x03）は key() 先頭で最優先処理済み（実行中はどの表示状態でも割り込み停止）。
      // raw モードで ISIG を落としているので SIGINT にはならずバイトで届く。idle/stopped では何もしない。
      default: break;
    }
  }

  // ---- プロセスピッカ（:attach 無引数） ----
  std::vector<const ProcessInfo*> pickFiltered() {
    std::vector<const ProcessInfo*> v;
    for (const auto& p : pick_) {
      if (!pickFilter_.empty()) {
        std::string hay = std::to_string(p.pid) + " " + p.name + " " + p.path;
        if (hay.find(pickFilter_) == std::string::npos) continue;
      }
      v.push_back(&p);
    }
    return v;
  }
  void pickerKey(int c) {
    auto fl = pickFiltered();
    int n = (int)fl.size();
    int page = std::max(1, term_.rows() - 5);
    switch (c) {
      case KeyEsc: mode_ = Mode::Normal; status_.clear(); break;
      case '\r': case '\n':
        if (n > 0 && pickSel_ < n) { pid_t pid = fl[pickSel_]->pid; mode_ = Mode::Normal; pickFilter_.clear();
          dbg_.post(cmd::Attach{pid}); status_.clear(); }
        break;
      case KeyUp: case 16 /*C-p*/: if (pickSel_ > 0) pickSel_--; pickHScroll_ = 0; break;
      case KeyDown: case 14 /*C-n*/: if (pickSel_ < n - 1) pickSel_++; pickHScroll_ = 0; break;
      case 6 /*C-f*/: pickSel_ = std::min(n - 1, pickSel_ + page); pickHScroll_ = 0; break;
      case 2 /*C-b*/: pickSel_ = std::max(0, pickSel_ - page); pickHScroll_ = 0; break;
      case KeyRight: pickHScroll_ += 8; break;          // 引数を右へスクロール
      case KeyLeft:  pickHScroll_ = std::max(0, pickHScroll_ - 8); break;
      case 127: case 8: if (!pickFilter_.empty()) { pickFilter_.pop_back(); pickSel_ = 0; pickHScroll_ = 0; } break;
      default: if (c >= 0x20 && c < 0x7f) { pickFilter_ += (char)c; pickSel_ = 0; pickHScroll_ = 0; } break;
    }
  }

  // ---- ブレイク編集（:be） ----
  void reloadBpe() { bpe_ = dbg_.breakpoints(); if (bpeSel_ >= (int)bpe_.size()) bpeSel_ = std::max(0, (int)bpe_.size() - 1); }
  void bpEditKey(int c) {
    int n = (int)bpe_.size();
    switch (c) {
      case KeyEsc: case 'q': mode_ = Mode::Normal; status_.clear(); break;
      case KeyUp:   if (bpeSel_ > 0) bpeSel_--; break;
      case KeyDown: if (bpeSel_ < n - 1) bpeSel_++; break;
      case 6 /*C-f*/: bpeSel_ = std::min(n - 1, bpeSel_ + std::max(1, term_.rows() - 5)); break;
      case 2 /*C-b*/: bpeSel_ = std::max(0, bpeSel_ - std::max(1, term_.rows() - 5)); break;
      case ' ': if (n > 0) { dbg_.post(cmd::ToggleEnabled{BpRef(bpe_[bpeSel_].id)}); } break;        // 有効⇄無効
      case 'd': case 127: if (n > 0) { dbg_.post(cmd::RemoveBreakpoint{BpRef(bpe_[bpeSel_].id)}); } break; // 削除
      case 'h': if (n > 0) { const auto& b = bpe_[bpeSel_]; // Soft⇄HW 実行 切替（ウォッチは対象外）
        if (b.kind == BpKind::Soft || b.kind == BpKind::HwExec) {
          BpKind nk = (b.kind == BpKind::Soft) ? BpKind::HwExec : BpKind::Soft;
          dbg_.post(cmd::RebuildBreakpoint{b.id, nk, b.addr, {}});
          status_ = tr_.tr(Msg::of(MsgId::UiBpEditKindToggled).num("id", b.id).str("kind", nk == BpKind::HwExec ? "HW" : "SW"));
        } } break;
      default: break;
    }
  }

  // ---- 対話シンボル一覧（:syms） ----
  static bool fuzzySubseq(const std::string& hay, const std::string& pat) {
    if (pat.empty()) return true;
    size_t j = 0;
    for (size_t i = 0; i < hay.size() && j < pat.size(); i++) if (hay[i] == pat[j]) j++;
    return j == pat.size();
  }
  void symsRebuild() {
    std::string lf; for (char c : symsFilter_) lf += (char)std::tolower((unsigned char)c);
    symsHits_.clear();
    for (const auto& e : symsAll_) {
      std::string ln; for (char c : e.name) ln += (char)std::tolower((unsigned char)c);
      // 空白区切りの各語が名前の部分列であれば一致（AND）
      bool ok = true; size_t i = 0, n = lf.size();
      while (i < n) { while (i < n && lf[i] == ' ') i++; size_t s = i; while (i < n && lf[i] != ' ') i++;
        if (s < i && !fuzzySubseq(ln, lf.substr(s, i - s))) { ok = false; break; } }
      if (ok) symsHits_.push_back(&e);
    }
    if (symsSortAddr_) std::sort(symsHits_.begin(), symsHits_.end(), [](const SymbolEntry* a, const SymbolEntry* b){ return a->addr < b->addr; });
    else std::sort(symsHits_.begin(), symsHits_.end(), [](const SymbolEntry* a, const SymbolEntry* b){ return a->name < b->name; });
    if (symsSel_ >= (int)symsHits_.size()) symsSel_ = std::max(0, (int)symsHits_.size() - 1);
  }
  void symsKey(int c) {
    int n = (int)symsHits_.size();
    switch (c) {
      case KeyEsc: mode_ = Mode::Normal; status_.clear(); break;
      case '\r': case '\n': if (n > 0 && symsSel_ < n) dbg_.post(cmd::ToggleBreakpointAt{symsHits_[symsSel_]->addr}); break;
      case '\t': symsSortAddr_ = !symsSortAddr_; symsRebuild(); break;
      case KeyUp:   if (symsSel_ > 0) symsSel_--; break;
      case KeyDown: if (symsSel_ < n - 1) symsSel_++; break;
      case 6 /*C-f*/: symsSel_ = std::min(n - 1, symsSel_ + std::max(1, term_.rows() - 5)); break;
      case 2 /*C-b*/: symsSel_ = std::max(0, symsSel_ - std::max(1, term_.rows() - 5)); break;
      case 127: case 8: if (!symsFilter_.empty()) { symsFilter_.pop_back(); symsRebuild(); } break;
      default: if (c >= 0x20 && c < 0x7f) { symsFilter_ += (char)c; symsRebuild(); } break;
    }
  }
  void cmdKey(int c) {
    int n = (int)cmdline_.size();
    if (cmdCursor_ > n) cmdCursor_ = n; if (cmdCursor_ < 0) cmdCursor_ = 0; // 念のため範囲内へ
    if (c == '\r' || c == '\n') { cmdMode_ = false; std::string l = cmdline_; cmdline_.clear(); cmdCursor_ = 0; runLine(l); }
    else if (c == KeyEsc) { cmdMode_ = false; cmdline_.clear(); cmdCursor_ = 0; }
    else if (c == 127 || c == 8) { if (cmdCursor_ > 0) { cmdline_.erase(cmdCursor_ - 1, 1); cmdCursor_--; } } // カーソル直前を削除
    else if (c == '\t') { auto comp = CommandInterpreter::complete(cmdline_, FrontEndKind::Tui); if (!comp.replacement.empty()) { cmdline_ = comp.replacement; cmdCursor_ = (int)cmdline_.size(); } }
    else if (c == KeyLeft)  { if (cmdCursor_ > 0) cmdCursor_--; }
    else if (c == KeyRight) { if (cmdCursor_ < n) cmdCursor_++; }
    else if (c == 1 /*C-a*/) { cmdCursor_ = 0; }   // 行頭
    else if (c == 5 /*C-e*/) { cmdCursor_ = n; }   // 行末
    else if (c >= 0x20 && c < 0x7f) { cmdline_.insert(cmdline_.begin() + cmdCursor_, (char)c); cmdCursor_++; } // カーソル位置に挿入
  }
  void overlayKey(int c) {
    int avail = term_.rows() - 2;
    int maxTop = (int)overlay_.size() - avail; if (maxTop < 0) maxTop = 0;
    // :x の数値/クラシックダンプ: 画面いっぱいで静的スクロール不可なので、矢印=1 行・
    // Space/C-f=1 画面でアドレス自体を前後させて読み直す（v1 のアドレスナビと同じ）。
    if (xNav_) {
      switch (c) {
        case KeyUp: case 'k':   xGoto(xCurAddr_ - (uint64_t)xRowBytes_);  return;
        case KeyDown: case 'j': xGoto(xCurAddr_ + (uint64_t)xRowBytes_);  return;
        case ' ': case 6 /*C-f*/: xGoto(xCurAddr_ + (uint64_t)xPageBytes_); return;
        case 'b': case 2 /*C-b*/: xGoto(xCurAddr_ - (uint64_t)xPageBytes_); return;
        case '\r': case '\n':   xGoto(xCurAddr_ + (uint64_t)xPageBytes_); return; // Enter=次の画面
        default: break; // ESC/q/: は下の共通処理へ
      }
    } else if (xActive_ && (c == '\r' || c == '\n')) { // i/s は可変長→Enter で続き（nextAddr から）
      ExamineResult ex; Msg err;
      bool ok = lastExSpec_.empty() ? dbg_.classicDump(lastExAddr_, xPageBytes_, ex, err)
                                    : dbg_.examine(lastExSpec_, lastExAddr_, ex, err);
      if (ok) openExamineOverlay(ex);
      return;
    }
    switch (c) {
      case KeyEsc: case 'q': overlay_.clear(); overlayTop_ = 0; break;
      case KeyUp:   if (overlayTop_ > 0) overlayTop_--; break;
      case KeyDown: if (overlayTop_ < maxTop) overlayTop_++; break;
      case ' ': case 6 /*C-f*/: overlayTop_ = std::min(maxTop, overlayTop_ + avail); break;
      case 'b': case 2 /*C-b*/: overlayTop_ = std::max(0, overlayTop_ - avail); break;
      case 'g': overlayTop_ = 0; break;
      case 'G': overlayTop_ = maxTop; break;
      case ':': overlay_.clear(); overlayTop_ = 0; cmdMode_ = true; cmdline_.clear(); cmdCursor_ = 0; break;
      default: break;
    }
  }

  // ---- コマンド ----
  // :x（書式なし）の既定ダンプバイト数。オーバレイの可視行数ぶん＝画面いっぱい（1 行 16 バイト）。
  // v1 defaultDumpBytes（interactive）と同じ考え方。見出し 1 行＋フッタ 1 行を除く。
  int classicDumpBytes() const { int h = std::max(1, term_.rows() - 3); return std::max(64, h * 16); }

  void runLine(const std::string& line) {
    interp_.setDefaultClassicBytes(classicDumpBytes()); // 画面高に追従（:x 書式なしのダンプ量）
    ParseResult pr = interp_.execute(line, FrontEndKind::Tui);
    switch (pr.kind) {
      case ParseResult::Empty: break;
      case ParseResult::Error: status_ = tr_.tr(pr.error); break;
      case ParseResult::Ui: handleUi(pr.action); break;
      case ParseResult::Posted:
        if (pr.action.kind == UiAction::ShowExamine) lastExSpec_ = parseExSpec(pr.line); // :x の書式を覚える
        if (pr.action.kind != UiAction::None) pending_[pr.request] = pr.action; // 完了後のフォローアップ
        status_.clear();
        break;
      default: break;
    }
  }

  void drainEvents() {
    std::vector<std::pair<RequestId, CommandResult>> fin;
    std::vector<Msg> notices; bool stopped = false;
    { std::lock_guard<std::mutex> lk(sink_.mu); fin.swap(sink_.finished); notices.swap(sink_.notices);
      stopped = sink_.justStopped; sink_.justStopped = false; }
    if (stopped) { cursor_ = 0; dTop_ = 0; dTrail_.clear(); status_.clear(); viewThread_ = 0; threadSel_ = 0; btTop_ = 0; focus_ = Focus::Disasm; term_.clearSelection(); term_.clearHover(); hoverStatus_.clear(); hoverRow_ = -1; refreshAnchor(); } // 新しい停止は停止スレッドへ・PC 追従（先頭=カーソル=PC）・backtrace 先頭・選択/ホバー解除・anchor 再評価
    for (auto& m : notices) { std::string s = tr_.tr(m); if (!s.empty()) status_ = s; }
    for (auto& [req, res] : fin) {
      // 結果メッセージを状態行へ（＋アドレス記述）
      auto lines = report_.commandResult(res);
      if (!lines.empty()) status_ = lines.front();
      auto it = pending_.find(req);
      if (it != pending_.end()) { followup(it->second, res); pending_.erase(it); }
    }
    // 停止理由を最下行へ（v1 の最下行メッセージ規則を再現）。auto 要約 / クラッシュ / syscall /
    // call 注釈 / notes。あれば最優先で見せる（空なら直前のコマンド結果等を温存）。
    if (stopped) { std::string sr = stopStatusLine(dbg_.stopInfo()); if (!sr.empty()) status_ = sr; }
  }

  // 停止理由の 1 行表示。stopReason（例外/auto/notes）に syscall・call 注釈を足す（v1 と同じ組み立て）。
  std::string stopStatusLine(const StopInfo& si) {
    std::string s = report_.stopReason(si);
    if (si.syscall) { std::string sc = si.syscall->text(); s += (s.empty() ? "\xe2\x86\x92 syscall: " : "  \xe2\x86\x92 ") + sc; }
    if (!si.callAnnotation.empty()) s += (s.empty() ? "\xe2\x86\x92 call: " : "  \xe2\x86\x92 ") + si.callAnnotation;
    return s;
  }

  void followup(const UiAction& a, const CommandResult& res) {
    switch (a.kind) {
      case UiAction::ShowValue:
        if (res.value) { char b[96]; uint64_t v = *res.value;
          if (a.format == 'x') snprintf(b, sizeof(b), "0x%llx", (unsigned long long)v);
          else if (a.format == 'd') snprintf(b, sizeof(b), "%lld", (long long)v);
          else snprintf(b, sizeof(b), "0x%llx (%lld)", (unsigned long long)v, (long long)v);
          status_ = a.text + " = " + b; }
        break;
      case UiAction::ShowExamine:
        if (auto ex = std::get_if<ExamineResult>(&res.payload)) {
          openExamineOverlay(*ex); // 継続位置＋アドレスナビ寸法もここで控える
        }
        break;
      case UiAction::ShowLines:
        if (auto lr = std::get_if<LinesResult>(&res.payload)) openOverlay(lr->title, lr->lines);
        break;
      case UiAction::EditAnnotation:
        // m キーの完了。既存注釈なら編集行（:ann <addr>,<name>[,<memo>]）をプリフィルして開く。
        // 新規登録は res.message（「シンボル登録: …／もう一度 m で編集」）が既に status に出ている。
        if (auto ed = std::get_if<AnnotationEdit>(&res.payload)) {
          if (ed->existing) {
            char hx[20]; snprintf(hx, sizeof(hx), "0x%llx", (unsigned long long)ed->addr);
            std::string l = std::string("ann ") + hx + "," + ed->name;
            if (!ed->memo.empty()) l += "," + ed->memo;
            cmdMode_ = true; cmdline_ = l; cmdCursor_ = (int)cmdline_.size();
            status_ = tr_.tr(Msg::of(MsgId::UiAnnEditHint));
          }
        }
        break;
      case UiAction::GotoDisasm:
        if (res.value) { cursor_ = *res.value; dTop_ = *res.value; dTrail_.clear(); } // ジャンプ: カーソルを表示先頭に
        break;
      case UiAction::ShowSymbol: {
        std::string w = (res.where && res.where->hasImage) ? formatDescribe(*res.where) : std::string();
        status_ = w.empty() ? tr_.tr(Msg::of(MsgId::UiSymNoneAt)) : w;
        break;
      }
      default: break;
    }
  }

  // :anchor の式を（停止中なら）今の状態で再評価する。停止毎・設定時に呼ぶ。
  void refreshAnchor() {
    if (anchorExpr_.empty()) { anchorValid_ = false; return; }
    uint64_t v = 0;
    anchorValid_ = (dbg_.state() == RunState::Stopped) && dbg_.evalExpr(anchorExpr_, v);
    if (anchorValid_) anchorVal_ = v;
  }
  // 逆アセンブル行のアドレス表示。優先順: 手動 anchor（式±off）＞ 手動 baseoff（イメージ相対）＞
  // 自動関数相対（autoFuncRel_。TEXT の関数内なら func+0xNN。lldb の <+N> 相当）＞ 生アドレス。
  std::string fmtAddrDisp(uint64_t a, uint64_t imageBase) {
    char b[80];
    if (anchorValid_) {
      if (a >= anchorVal_) snprintf(b, sizeof(b), "%s+0x%llx", anchorExpr_.c_str(), (unsigned long long)(a - anchorVal_));
      else                 snprintf(b, sizeof(b), "%s-0x%llx", anchorExpr_.c_str(), (unsigned long long)(anchorVal_ - a));
      return b;
    }
    if (baseRel_ && imageBase) { snprintf(b, sizeof(b), "0x%012llx", (unsigned long long)(a - imageBase)); return b; }
    if (autoFuncRel_) { // 自動: その命令が属する関数相対（シンボルが引ける＝TEXT のコードのみ）
      SymbolRef sr = dbg_.describe(a);
      if (sr.hasSymbol && !sr.symbol.empty()) {
        // 一覧の桁揃えのため、オフセットは +0（関数先頭）も含め常に 0 詰め 4 桁で出す
        // （例 func+0x0000 / func+0x0014）。call 先注釈（target.symbol）はこの経路を通らない。
        snprintf(b, sizeof(b), "%s+0x%04llx", sr.symbol.c_str(), (unsigned long long)sr.symbolOffset);
        return b;
      }
    }
    snprintf(b, sizeof(b), "0x%012llx", (unsigned long long)a);
    return b;
  }

  void handleUi(const UiAction& a) {
    switch (a.kind) {
      case UiAction::Quit: quit_ = true; break;
      case UiAction::SetAnchor:
        if (a.text.empty()) {
          if (!anchorExpr_.empty()) { refreshAnchor(); status_ = tr_.tr(Msg::of(anchorValid_ ? MsgId::UiAnchorSet : MsgId::UiAnchorUnresolved).str("expr", anchorExpr_)); }
          else if (autoFuncRel_) status_ = tr_.tr(Msg::of(MsgId::UiAnchorAuto));
          else status_ = tr_.tr(Msg::of(MsgId::UiAnchorNone));
        } else if (a.text == "auto") { // 自動関数相対（既定）に戻す
          anchorExpr_.clear(); anchorValid_ = false; autoFuncRel_ = true; status_ = tr_.tr(Msg::of(MsgId::UiAnchorAuto));
        } else if (a.text == "-" || a.text == "off") { // 自動も手動も解除＝生アドレス
          anchorExpr_.clear(); anchorValid_ = false; autoFuncRel_ = false; status_ = tr_.tr(Msg::of(MsgId::UiAnchorCleared));
        } else {
          anchorExpr_ = a.text; refreshAnchor();
          status_ = tr_.tr(Msg::of(anchorValid_ ? MsgId::UiAnchorSet : MsgId::UiAnchorUnresolved).str("expr", anchorExpr_));
        }
        break;
      case UiAction::ShowRegisters: openOverlay(tr_.tr(Msg::of(MsgId::UiRegsTitle)), report_.registers(dbg_.registers())); break;
      case UiAction::ShowRegister: { uint64_t v = 0; if (dbg_.readRegister(a.text, v)) { char b[32]; snprintf(b, sizeof(b), "0x%llx", (unsigned long long)v); status_ = a.text + " = " + b; } else status_ = tr_.tr(Msg::of(MsgId::UiUnknownRegister).str("name", a.text)); break; }
      case UiAction::ShowVectorRegisters: openOverlay(tr_.tr(Msg::of(MsgId::UiVecTitle)), report_.vectorRegisters(dbg_.vectorRegisters(), a.text)); break;
      case UiAction::ShowDebugRegisters: openOverlay(tr_.tr(Msg::of(MsgId::UiDrTitle)), report_.debugRegisters(dbg_.debugRegisters())); break;
      case UiAction::ShowSyscallWatch: openOverlay(tr_.tr(Msg::of(MsgId::UiTitleSyscall)), report_.syscallWatch(dbg_.syscallWatch())); break;
      case UiAction::ShowSyscallStop: openOverlay(tr_.tr(Msg::of(MsgId::UiTitleSyscall)), report_.syscallStop(dbg_.syscallWatch())); break;
      case UiAction::ShowSyscallNames: { SyscallNameList ns; Msg err;
        if (Debugger::syscallNames(a.text, ns, err)) openOverlay(tr_.tr(Msg::of(MsgId::UiTitleSyscallNames)), report_.syscallNames(ns));
        else status_ = tr_.tr(err); break; }
      case UiAction::SetBaseRelative: baseRel_ = a.flag; status_ = tr_.tr(Msg::of(a.flag ? MsgId::UiBaseoffOn : MsgId::UiBaseoffOff)); break;
      case UiAction::SetAutocmd:
        if (a.text == "on") dbg_.setAutocmd(true); else if (a.text == "off") dbg_.setAutocmd(false);
        status_ = tr_.tr(Msg::of(dbg_.autocmdEnabled() ? MsgId::UiAutocmdOn : MsgId::UiAutocmdOff)); break;
      case UiAction::PrintBacktrace: // 側枠は数行しか映らないので、全フレームをスクロール可能なオーバレイに出す
        openOverlay(tr_.tr(Msg::of(MsgId::UiTitleBacktrace)), report_.backtrace(dbg_.backtrace(viewThread_, viewThread_ != 0))); break;
      case UiAction::ShowBreakpoints: openOverlay(tr_.tr(Msg::of(MsgId::UiTitleBreakpoints)), report_.breakpoints(dbg_.breakpoints(), dbg_.pendingBreakpoints().names)); break;
      case UiAction::ShowImages: openOverlay(tr_.tr(Msg::of(MsgId::UiTitleImages)), report_.images(dbg_.images())); break;
      case UiAction::ShowSegments: openOverlay(tr_.tr(Msg::of(MsgId::UiTitleSegments)), report_.segments(dbg_.segments(a.text))); break;
      case UiAction::ShowSymbols: { // 対話シンボル一覧（絞込・並び替え・Enter でブレイク）
        SymbolPage sp = dbg_.symbols(a.text, "", 0); // 全件取得（絞込は TUI 側で）
        symsAll_ = sp.entries; symsImage_ = sp.image; symsFilter_ = a.text2; symsSortAddr_ = true; symsSel_ = symsTop_ = 0;
        symsRebuild(); mode_ = Mode::Syms; break;
      }
      case UiAction::ShowAnnotations: openOverlay(tr_.tr(Msg::of(MsgId::UiTitleAnnotations)), report_.annotations(dbg_.annotations(a.text))); break;
      case UiAction::ShowHelp: {
        // TUI の help は「キー操作（1 文字）」と「コマンド（: で始める）」を分けて表示する。
        std::vector<std::string> lines;
        auto add = [&](MsgId m) { lines.push_back(tr_.tr(Msg::of(m))); };
        add(MsgId::UiHelpKeysTitle);
        for (MsgId m : { MsgId::UiKeyColon, MsgId::UiKeyStep, MsgId::UiKeyNext, MsgId::UiKeyNextHw,
                         MsgId::UiKeyCont, MsgId::UiKeyAuto, MsgId::UiKeyInterrupt, MsgId::UiKeyReg, MsgId::UiKeyBp, MsgId::UiKeyLayout,
                         MsgId::UiKeyBytes, MsgId::UiKeyAnnotate, MsgId::UiKeyThread, MsgId::UiKeyCursor, MsgId::UiKeyPage, MsgId::UiKeyEsc, MsgId::UiKeyQuit })
          lines.push_back("  " + tr_.tr(Msg::of(m)));
        lines.push_back("");
        add(MsgId::UiHelpMouseTitle);
        for (MsgId m : { MsgId::UiMouseHelpClick, MsgId::UiMouseHelpDouble, MsgId::UiMouseHelpShift,
                         MsgId::UiMouseHelpOption, MsgId::UiMouseHelpDrag, MsgId::UiMouseHelpWheel,
                         MsgId::UiMouseHelpHover })
          lines.push_back("  " + tr_.tr(Msg::of(m)));
        lines.push_back("");
        add(MsgId::UiHelpCmdsTitle);
        auto cmds = report_.commandList(":", /*skipBatchOnly=*/true); // コマンドは : 始まり・TUI 不可の BatchOnly は除外
        lines.insert(lines.end(), cmds.begin(), cmds.end());
        auto note = report_.exprNote(); // 式の書き方（lib/current・探索順）を末尾に
        lines.insert(lines.end(), note.begin(), note.end());
        auto mnote = report_.mapNote(); // map の書式例（@v/@s・値オフセット自動）
        lines.insert(lines.end(), mnote.begin(), mnote.end());
        openOverlay(tr_.tr(Msg::of(MsgId::UiTitleHelp)), lines);
        break;
      }
      case UiAction::ShowDefaultLib: { std::string d = dbg_.defaultLib(); status_ = d.empty() ? tr_.tr(Msg::of(MsgId::UiDefaultLibAutoShort)) : tr_.tr(Msg::of(MsgId::UiDefaultLib).str("name", d)); break; }
      case UiAction::FollowPc: cursor_ = 0; dTop_ = 0; dTrail_.clear(); break; // PC へ追従（先頭=カーソル=PC）
      case UiAction::OpenProcessPicker:
        pick_ = Debugger::processes(); pickFilter_.clear(); pickSel_ = pickTop_ = 0; mode_ = Mode::Picker; break;
      case UiAction::OpenBreakpointEditor:
        reloadBpe(); bpeSel_ = bpeTop_ = 0; mode_ = Mode::BpEdit; break;
      case UiAction::SetMouse:
        term_.setMouse(a.flag); status_ = tr_.tr(Msg::of(a.flag ? MsgId::UiMouseOn : MsgId::UiMouseOff)); break;
      case UiAction::ToggleMouse:
        term_.setMouse(!term_.mouseOn()); status_ = tr_.tr(Msg::of(term_.mouseOn() ? MsgId::UiMouseOn : MsgId::UiMouseOff)); break;
      case UiAction::ContinueExamine: continueExamine(a.text); break;
      default: status_ = tr_.tr(Msg::of(MsgId::UiCmdUnsupported)); break;
    }
  }

  void openOverlay(const std::string& title, std::vector<std::string> lines) {
    overlay_.clear(); overlay_.push_back(title); for (auto& l : lines) overlay_.push_back(l); overlayTop_ = 0;
    xActive_ = false; xNav_ = false; // 既定は非 :x（:x は openExamineOverlay で立て直す）
  }

  // :x の結果をオーバレイへ。アドレスナビ用の寸法（行/画面バイト数）も控える（v1 g_x* 相当）。
  void openExamineOverlay(const ExamineResult& ex) {
    openOverlay(report_.examineTitle(ex), report_.examine(ex));
    xActive_ = true;
    xNav_ = (ex.kind == ExamineKind::Values || ex.kind == ExamineKind::Classic); // i/s は可変長→Enter で続き
    xCurAddr_ = ex.addr;
    xPageBytes_ = std::max(1, (int)(ex.nextAddr - ex.addr));
    xRowBytes_ = (ex.lines.size() >= 2) ? std::max(1, (int)(ex.lines[1].addr - ex.lines[0].addr)) : xPageBytes_;
    lastExAddr_ = ex.nextAddr; haveLastEx_ = true;
  }

  // 指定アドレスから現在の書式で読み直してオーバレイを更新（アドレスナビ）。読めない所は "**"（止めない）。
  void xGoto(uint64_t addr) {
    ExamineResult ex; Msg err;
    bool ok = lastExSpec_.empty() ? dbg_.classicDump(addr, xPageBytes_, ex, err)
                                  : dbg_.examine(lastExSpec_, addr, ex, err);
    if (!ok) { status_ = tr_.tr(err); return; }
    openExamineOverlay(ex);
  }

  // "x/8xb 式" / "x /8xb 式" から書式 "8xb" を取り出す（hExamine と同じ規則）。無ければ空。
  static std::string parseExSpec(const std::string& line) {
    size_t i = line.find_first_not_of(" \t"); if (i == std::string::npos) return "";
    size_t j = line.find_first_of(" \t", i); std::string cmd = line.substr(i, j == std::string::npos ? std::string::npos : j - i);
    if (cmd.size() > 2 && cmd[0] == 'x' && cmd[1] == '/') return cmd.substr(2);
    if (j == std::string::npos) return "";
    size_t k = line.find_first_not_of(" \t", j); if (k == std::string::npos) return "";
    size_t l = line.find_first_of(" \t", k); std::string t = line.substr(k, l == std::string::npos ? std::string::npos : l - k);
    return (!t.empty() && t[0] == '/') ? t.substr(1) : std::string();
  }

  // :x（式なし）の続き。前回位置から書式（override 優先）で再表示し、継続位置を進める。
  void continueExamine(const std::string& override) {
    if (!haveLastEx_) { status_ = tr_.tr(Msg::of(MsgId::UiExamineNoPrev)); return; }
    std::string spec = override.empty() ? lastExSpec_ : override;
    ExamineResult ex; Msg err;
    bool ok = spec.empty() ? dbg_.classicDump(lastExAddr_, classicDumpBytes(), ex, err) : dbg_.examine(spec, lastExAddr_, ex, err);
    if (!ok) { status_ = tr_.tr(err); return; }
    lastExSpec_ = spec;
    openExamineOverlay(ex); // 継続位置＋アドレスナビ寸法もここで控える
  }

  // 表示中スレッドの PC。停止スレッドは stopInfo、別スレッドは rip/pc レジスタから。
  uint64_t threadPc(ThreadId t) {
    if (t == 0) return dbg_.stopInfo().pc;
    auto rs = dbg_.registers(t);
    for (const auto& r : rs.regs) if (r.name == "rip" || r.name == "pc") return r.value;
    return 0;
  }
  // 逆アセンブル表示の先頭アドレス（dTop_=0 は PC 追従＝PC を先頭）。v1 g_disasmFollow?pc:g_disasmTop。
  uint64_t viewTop() { return dTop_ ? dTop_ : threadPc(viewThread_); }
  // 選択カーソルのアドレス（cursor_=0 は PC 追従＝PC をカーソル）。
  uint64_t cursorAddr() { return cursor_ ? cursor_ : threadPc(viewThread_); }

  // --- v1 の逆アセンブル カーソル/スクロールモデル移植 ---
  // 表示を 1 命令下へ送る（先頭 = 次命令。追従解除）。v1 moveDisasm(+1)。
  bool scrollDown1() { uint64_t t = viewTop(); uint64_t n = dbg_.insnAfter(t); if (n && n != t) { dTrail_.push_back(t); dTop_ = n; return true; } return false; } // 通過した先頭境界を記録
  // 命令の最小刻み（arm64=4 固定長 / x86=1）。上送りの保険で使う。arch は不変なので一度だけ引く。
  int insnStep() { if (!insnStep_) insnStep_ = (dbg_.arch().name == "arm64") ? 4 : 1; return insnStep_; }
  // 表示を 1 命令上へ送る（先頭 = 直前命令。追従解除）。動けたら true。v1 moveDisasm(-1)＋moveCursor の保険。
  // disasmBack が同期できない（非コード境界・関数先頭付近など）ときは、上がまだ読めるなら最小刻みだけ
  // 強制的に上へ送る（非コードでも ▸ が必ず動く＝「それ以上上に行けない」を防ぐ。v1 moveCursor の最後の保険）。
  bool scrollUp1() {
    uint64_t t = viewTop();
    // まず trail（下スクロールで通過した境界）を逆再生＝描画と必ず一致し、後方再デコードの churn を出さない。
    if (!dTrail_.empty()) { uint64_t p = dTrail_.back(); dTrail_.pop_back(); if (p != t) { dTop_ = p; return true; } }
    uint64_t p = dbg_.disasmBack(t, 1);
    if (p && p != t) { dTop_ = p; return true; }
    int step = insnStep();
    if (t >= (uint64_t)step && dbg_.readMemory(t - step, 1).ok) { dTop_ = t - step; return true; }
    return false; // メモリ先頭等、これ以上上が無い
  }
  // top から height 行に実際に収まる最後の命令アドレス（見出し/ソース行も 1 行と数える）。v1 disasmLastVisible。
  // エンジンの disassemble が maxRows で既に可視分だけ返すので、その最後の行のアドレスがそれ。
  uint64_t disasmLastVisible(uint64_t top, int height) {
    if (height <= 0) return 0;
    DisasmOptions o; o.withSource = true; o.maxRows = height;
    DisasmResult dr = dbg_.disassemble(top, height, o, viewThread_);
    return dr.lines.empty() ? 0 : dr.lines.back().addr;
  }
  // top から前方デコードして base の直前の命令アドレスを返す（描画起点と一致＝▸ が必ず可視）。v1 prevInsnAddr。
  uint64_t prevInsnFromTop(uint64_t top, uint64_t base) {
    DisasmOptions o; o.withSource = false; o.maxRows = 0;
    DisasmResult dr = dbg_.disassemble(top, std::max(2, disasmRows_ + 4), o, viewThread_);
    uint64_t prev = 0;
    for (const auto& l : dr.lines) { if (l.addr >= base) break; prev = l.addr; }
    return prev;
  }
  // 選択カーソルが実際に描画される可視範囲に入るまで表示先頭を送る。見出し/ソース行で可視命令数が
  // height より減っても ▸ を画面外に落とさない（v1 の「↓ 連打でカーソルを見失う」不具合対策）。v1 ensureCursorVisible。
  void ensureCursorVisible() {
    if (!cursor_) return; // 追従中（カーソル=PC）は常に可視
    int h = std::max(1, disasmRows_);
    for (int guard = 0; guard < h * 2 + 8; guard++) {
      uint64_t top = viewTop();
      if (cursor_ < top) { if (!scrollUp1()) break; continue; } // 上にはみ出し → 先頭を上へ（動けなければ打切り）
      uint64_t last = disasmLastVisible(top, h);
      if (last == 0 || cursor_ <= last) break; // 可視範囲に収まった
      uint64_t before = top; scrollDown1(); if (viewTop() == before) break; // 下にはみ出し
    }
  }
  // 行全体へ SGR 属性 attr（反転 \x1b[7m / 下線 \x1b[4m 等）を掛ける。内側の reset("\x1b[0m"。注釈の
  // 薄色終端など)の直後に attr を貼り直し、行末まで属性が切れないようにする（注釈ありの行でも全体に掛かる）。
  std::string wrapAttr(const std::string& s, const char* attr) {
    std::string out = attr; size_t i = 0;
    while (i < s.size()) {
      if (s.compare(i, 4, "\x1b[0m") == 0) { out += "\x1b[0m"; out += attr; i += 4; }
      else out += s[i++];
    }
    out += "\x1b[0m"; return out;
  }
  // 選択カーソルを 1 命令 上/下 へ。v1 moveCursor。
  void moveCursor(int dir) {
    uint64_t base = cursorAddr();
    if (dir > 0) { // 下: 次命令（前方デコードで厳密）
      uint64_t nx = dbg_.insnAfter(base);
      if (!nx || nx == base) { if (!cursor_) cursor_ = base; return; } // 末尾: 選択だけ
      cursor_ = nx; ensureCursorVisible(); return;
    }
    // 上: 表示先頭より下にいるなら直前命令へ（描画起点から辿るので ▸ は必ず可視）
    uint64_t top = viewTop();
    if (base > top) { uint64_t p = prevInsnFromTop(top, base); if (p) { cursor_ = p; ensureCursorVisible(); return; } }
    // 表示先頭にいる（直前命令は画面外）: 表示を 1 命令上へ送り、新しい先頭を選択。
    // scrollUp1 は disasmBack 非同期時も最小刻みで強制上送りするので、非コード境界でも進める。
    if (scrollUp1()) { cursor_ = viewTop(); return; }
    if (!cursor_) cursor_ = base; // メモリ先頭等、本当にこれ以上上が無い → 現在位置を選択だけ
  }

  // スレッド選択を dir 方向へ動かし、表示中スレッドを更新（逆アセ/reg/bt が追従）。
  void threadSelMove(int dir) {
    auto th = dbg_.threads(); int n = (int)th.size(); if (n == 0) return;
    threadSel_ = std::max(0, std::min(n - 1, threadSel_ + dir));
    viewThread_ = th[threadSel_].isStopThread ? 0 : th[threadSel_].id;
    cursor_ = 0; dTop_ = 0; dTrail_.clear(); btTop_ = 0; // 新スレッドは PC 追従（先頭=カーソル=PC）・backtrace 先頭から
  }

  // Ctrl+F / Ctrl+B: フォーカス中の枠を 1 ページ（直近に描画した表示行数）進める／戻す。
  // ページ幅は各 render* が記録した可視行数。上限はそれぞれのクランプ（render / threadSelMove）に任せる。
  void pageScroll(int dir) {
    if (dbg_.state() != RunState::Stopped) return;
    if (focus_ == Focus::Threads) { int p = std::max(1, threadRows_); for (int k = 0; k < p; k++) threadSelMove(dir); }
    else if (focus_ == Focus::Backtrace) { btTop_ += dir * std::max(1, btRows_); if (btTop_ < 0) btTop_ = 0; } // 上限は renderBacktrace でクランプ
    else { // Disasm: 1 ページぶん表示先頭を上下へ（カーソル＝表示先頭）。矢印スクロールと同じ scrollDown1/
      // scrollUp1 を n 回呼ぶ＝下で通過した境界を trail に積み、上で pop して正確に逆再生する。これで
      // Ctrl+F→Ctrl+B が厳密に戻る（F×2→B×2 で元のアドレス）。直接 disasmBack(n) は x86 の後方
      // デコードが関数境界で 1 命令ズレて「戻らず上へ行き過ぎる」ため使わない。
      int n = std::max(1, disasmRows_ - 1);
      for (int i = 0; i < n; i++) { if (!(dir > 0 ? scrollDown1() : scrollUp1())) break; }
      cursor_ = viewTop(); // カーソルを表示先頭に置く（小さい枠でも必ず見える）
    }
  }

  // ---- 描画 ----
  // 列 [col, col+width) の 1 行を空白で消す（clearLine は物理行全体を消すので 2 カラムでは隣列を壊す）。
  void clearCols(int col, int row, int width) { if (width > 0) term_.putAt(col, row, std::string((size_t)width, ' ')); }
  // 2 カラム標準のレジスタ列幅（1 本=26 桁）。height 行に全 n 本を収めるのに要るサブ列数を基準に、
  // 逆アセンブルを 44 桁以上残す範囲で上限を掛ける。返り値は 26 の倍数＝renderRegs が実際に描くサブ列数と一致。
  int regWidthFor(int height, int cols) {
    int n = (int)dbg_.registers(viewThread_).regs.size();
    int need = (n + std::max(1, height) - 1) / std::max(1, height); // 全部収めるのに要るサブ列数
    int cap = std::max(1, (cols - 44) / 26);                        // 逆アセを 44 桁以上残すサブ列上限
    int ncol = std::max(1, std::min(need, cap));
    return ncol * 26;
  }
  // クリック/ホバー列が逆アセ枠内か（2 カラム時に右のレジスタ列を逆アセ命令行と誤認しないゲート）。
  bool inDisasmCols(int col) const { return col >= dColL_ && col < dColR_; }

  void render() {
    int rows = term_.rows(), cols = term_.cols();
    // ビュー種別（通常/オーバーレイ/ピッカ/編集/シンボル）が変わった瞬間に選択反転・ホバー下線を消す。
    // 選択/ホバーは画面座標ベースなので、別画面（help 等）に切り替わると無関係な位置に重なって見える
    // （flush が selActive_/hoverActive_ を内容に関係なく重ねるため）。遷移時だけ消せば、同一画面内の
    // 選択（overlay 上のテキスト選択コピー等）はそのまま使える。
    int vk = !overlay_.empty() ? 100 : (int)mode_;
    if (vk != lastViewKind_) { term_.clearSelection(); term_.clearHover(); hoverStatus_.clear(); hoverRow_ = -1; selecting_ = false; lastViewKind_ = vk; }
    if (mode_ == Mode::Picker) { renderPicker(rows, cols); return; }
    if (mode_ == Mode::BpEdit) { renderBpEdit(rows, cols); return; }
    if (mode_ == Mode::Syms) { renderSyms(rows, cols); return; }
    if (!overlay_.empty()) { renderOverlay(rows, cols); return; }
    // ヘッダ
    std::string state = dbg_.state() == RunState::Stopped ? "stopped" : dbg_.state() == RunState::Running ? "running" : "idle";
    char hb[96]; snprintf(hb, sizeof(hb), "ta2tui  pid:%d  [%s]", (int)dbg_.pid(), state.c_str());
    std::string hdr = hb;
    if (dbg_.state() == RunState::Stopped) {
      auto si = dbg_.stopInfo();
      std::string w = formatDescribe(si.where);
      if (w.empty()) { char ab[24]; snprintf(ab, sizeof(ab), "0x%llx", (unsigned long long)si.pc); w = ab; }
      hdr += "  @ " + w;
    }
    term_.putAt(0, 0, "\x1b[7m" + ui::fitWidth(hdr, cols) + "\x1b[0m");

    if (dbg_.state() != RunState::Stopped) {
      for (int y = 1; y < rows - 1; y++) term_.clearLine(y); // 全画面モードからの残骸を消す
      term_.putAt(0, 2, dbg_.state() == RunState::Running ? tr_.tr(Msg::of(MsgId::UiRunningHint))
                                                          : tr_.tr(Msg::of(MsgId::UiIdleHint)));
      renderBottom(rows, cols);
      term_.flush();
      return;
    }

    auto th = dbg_.threads();
    bool multi = th.size() > 1;
    const int GAP = 2;
    if (layout_ == 0 && cols >= 60) {
      // 標準（2 カラム・v1 相当）: 左=逆アセンブル（縦長）/ 右=レジスタ（複数スレッド時はその下にスレッド枠）/ 下段=backtrace 全幅。
      int H = rows - 2;                                   // 行0=ヘッダ, 最下=ステータス
      int bh = std::min(std::max(H / 3, 6), 14); bh = std::min(bh, H - 4); if (bh < 3) bh = 0; // 下段 backtrace 高
      int topH = H - bh - (bh > 0 ? 1 : 0);               // 上段（逆アセ/レジスタ）高
      int rw = regWidthFor(topH, cols);                   // レジスタ列幅（全部収まる幅。逆アセを 44 桁以上残す）
      int leftW = cols - rw - GAP;                        // 逆アセンブル幅
      int rcol = cols - rw;                               // レジスタ列の開始桁
      dPaneA_ = 1; renderDisasm(0, 1, topH, leftW); dPaneB_ = 1 + topH;
      // 右列: レジスタ、複数スレッドならその下にスレッド枠。
      int tH = multi ? std::min(1 + (int)th.size(), topH - 6) : 0; if (tH < 2) tH = 0;
      int regH = topH - (tH > 0 ? tH + 1 : 0);
      renderRegs(rcol, 1, regH, rw);
      tPaneA_ = tPaneB_ = -1;
      if (tH > 0) { int trow = 1 + regH + 1; tPaneA_ = trow; renderThreads(rcol, trow, tH, rw, th); tPaneB_ = trow + tH; }
      bPaneA_ = bPaneB_ = -1;
      if (bh > 0) { int brow = 1 + topH + 1; bPaneA_ = brow; renderBacktrace(0, brow, bh, cols); bPaneB_ = brow + bh; }
      // どのペインも描かない“隙間”＝上段と backtrace の区切り行（全幅）を毎回消す
      //（直前のオーバーレイ＝:x ダンプ等の残骸がそのまま残るのを防ぐ）。
      // 左右カラム間の縦ギャップは別途消さない: renderDisasm の putAt が毎行 \x1b[K で行末まで
      // 消すため既にクリア済みで、ここで clearCols すると putAt の \x1b[K が右のレジスタ列まで消してしまう。
      if (bh > 0) term_.clearLine(1 + topH);
    } else {
      // 縦積み（1=コード広め / 2=逆アセのみ / 3=レジスタ重視、および cols<60 の標準フォールバック）。
      int R = 6, B = 5;
      switch (layout_) {
        case 1: R = 4; B = 3; break;
        case 2: R = 0; B = 0; break;
        case 3: R = 12; B = 3; break;
        default: break; // 0（狭端末フォールバック）は既定 R=6/B=5
      }
      int T = (multi && layout_ != 2) ? std::min(5, 1 + (int)th.size()) : 0;
      int D = rows - 1 - R - B - T - 1; if (D < 3) { D = std::max(3, rows - 2); R = B = T = 0; }
      int row = 1;
      dPaneA_ = row; row = renderDisasm(0, row, D, cols); dPaneB_ = row;
      if (R > 0) row = renderRegs(0, row, R, cols);
      tPaneA_ = tPaneB_ = -1; if (T > 0) { tPaneA_ = row; row = renderThreads(0, row, T, cols, th); tPaneB_ = row; }
      bPaneA_ = bPaneB_ = -1; if (B > 0) { bPaneA_ = row; row = renderBacktrace(0, row, B, cols); bPaneB_ = row; }
    }
    renderBottom(rows, cols);
    term_.flush();
  }

  // スレッド枠（★=停止スレッド / 👁=表示中。Tab でフォーカスし ↑↓ で表示切替）。
  int renderThreads(int col, int top, int h, int width, const std::vector<ThreadInfo>& th) {
    bool focus = (focus_ == Focus::Threads);
    threadRows_ = std::max(1, h - 1); // 見出し 1 行を除いた可視行数（Ctrl+F/B の 1 ページ幅）
    ThreadId viewT = viewThread_;
    std::string title = std::string(focus ? "▶" : "") + "threads " + std::to_string(th.size());
    term_.putAt(col, top, "\x1b[2m" + ui::fitWidth(title, width) + "\x1b[0m");
    int y = 1;
    for (int i = 0; i < (int)th.size() && y < h; i++, y++) {
      const auto& t = th[i];
      bool isView = (viewT == 0 && t.isStopThread) || (viewT != 0 && t.id == viewT);
      char tb[64]; snprintf(tb, sizeof(tb), "%s%s tid 0x%x", t.isStopThread ? "★" : "  ", isView ? "👁" : "  ", (unsigned)t.id);
      std::string s = tb;
      if (focus && i == threadSel_) s = "\x1b[7m" + ui::fitWidth(s, width) + "\x1b[0m";
      else s = ui::fitWidth(s, width);
      term_.putAt(col, top + y, s);
    }
    for (; y < h; y++) clearCols(col, top + y, width);
    return top + h;
  }

  int renderDisasm(int col, int top, int h, int cols) {
    disasmRows_ = std::max(1, h); // Ctrl+F/B の 1 ページ幅
    dColL_ = col; dColR_ = col + cols; // マウス判定用に逆アセ枠の列範囲を記録（2 カラム時の誤認防止）
    // 関数見出し・ソース行も 1 行と数えて枠の高さ h で打ち切る（withSource + maxRows）。
    DisasmOptions o; o.withSource = true; o.maxRows = h;
    DisasmResult dr = dbg_.disassemble(viewTop(), h, o, viewThread_);
    rowAddr_.clear(); rowSymAddr_.clear(); rowSymDesc_.clear(); rowFrameAddr_.clear(); // 毎フレーム作り直し（backtrace 分も）
    int bytew = 0; // d トグル時のバイト列桁揃え幅（可視行中の最大命令長。arm64=4 固定 / x86 は可変）
    if (showBytes_) { for (const auto& l : dr.lines) bytew = std::max(bytew, (int)l.bytes.size()); if (bytew > 15) bytew = 15; }
    int y = 0;
    std::string lastSrc; // 直前に出したソース行（重複抑制）
    for (const auto& l : dr.lines) {
      if (y >= h) break;
      if (l.funcHeader && !l.funcHeader->empty()) { // 関数見出し（シアン）
        term_.putAt(col, top + y, ui::fitWidth("\x1b[36m" + *l.funcHeader + ":\x1b[0m", cols)); if (++y >= h) break;
      }
      if (l.source) { // ソース行（薄色）。同じ行の連続は出さない
        char sb[32]; snprintf(sb, sizeof(sb), "%s:%d", l.source->file.c_str(), l.source->line);
        std::string key = sb; std::string txt = l.source->text;
        size_t a0 = txt.find_first_not_of(" \t"); txt = (a0 == std::string::npos) ? std::string() : txt.substr(a0);
        std::string srcline = std::string("    \x1b[2m") + sb + "  " + txt + "\x1b[0m";
        if (key != lastSrc) { term_.putAt(col, top + y, ui::fitWidth(srcline, cols)); lastSrc = key; if (++y >= h) break; }
      }
      bool isCursor = (cursor_ != 0 && l.addr == cursor_); // 選択カーソル行（PC 追従中 cursor_==0 は出さない）
      std::string mark = l.bp.kind != BpMark::None ? (l.bp.kind == BpMark::Soft ? "\x1b[31m●\x1b[0m" : "\x1b[33m◆\x1b[0m") : " ";
      std::string cur = isCursor ? "\x1b[1m▸\x1b[0m" : " "; // ▸ は選択カーソル行のみ（PC は行全体の反転バーで示す。v1 と同じ）
      std::string ab = fmtAddrDisp(l.addr, dr.imageBase);
      std::string bc; // 生バイト列（薄色）。アドレスとニーモニックの間に桁揃えして挿入
      if (showBytes_) {
        std::string hb;
        for (size_t i = 0; i < l.bytes.size(); i++) { char t[4]; snprintf(t, sizeof(t), "%02x", l.bytes[i]); if (i) hb += ' '; hb += t; }
        int w = bytew > 0 ? bytew * 3 - 1 : 0;
        if ((int)hb.size() < w) hb.append(w - (int)hb.size(), ' '); // 短い命令は右側を空白で埋めて揃える
        bc = "\x1b[2m" + hb + "\x1b[0m  ";
      }
      std::string line = mark + cur + " " + ab + "  " + bc + l.mnemonic + (l.opStr.empty() ? "" : (" " + l.opStr));
      // 飛び先シンボル／システムコールを行末に注釈（v1 と同じ "  ; " / "  ; → " 形式。注釈名も含む）。
      if (l.target) {
        if (!l.target->indirect) { // 直接 call/jmp: 解決済みシンボルを付す
          if (l.target->resolved && !l.target->symbol.empty()) line += "  \x1b[2m; " + l.target->symbol + "\x1b[0m";
        } else if (l.target->resolved) { // 間接 call/jmp を PC 行でレジスタ状況から解いた飛び先
          char hb[24]; snprintf(hb, sizeof(hb), "0x%llx", (unsigned long long)l.target->addr);
          line += std::string("  \x1b[2m; \xe2\x86\x92 ") + hb + (l.target->symbol.empty() ? "" : ("  " + l.target->symbol)) + "\x1b[0m";
        } else {
          line += "  \x1b[2m; \xe2\x86\x92 " + tr_.tr(Msg::of(MsgId::UiBranchUnresolved)) + "\x1b[0m";
        }
      }
      if (l.syscall) line += "  \x1b[2m; \xe2\x86\x92 " + l.syscall->text() + "\x1b[0m"; // これから呼ぶシステムコール
      if (!l.callAnnotation.empty()) line += "  \x1b[2m; \xe2\x86\x92 " + l.callAnnotation + "\x1b[0m"; // これから呼ぶ既知関数/文字列引数（v1 相当）
      // v1 と同様、まず全幅へ整えてから属性を掛ける（行全体に広がる反転バー／下線になる）。
      std::string out = ui::fitWidth(line, cols);
      if (l.isPc) out = wrapAttr(out, "\x1b[7m");         // PC 行は行全体を反転（v1 の反転バー）
      else if (isCursor) out = wrapAttr(out, "\x1b[4m");  // カーソル行（PC でない）は行全体に下線
      term_.putAt(col, top + y, out);
      rowAddr_[top + y] = l.addr; // この画面行＝この命令（マウスクリック用）
      // Shift/Option クリックの対象: call/jmp で飛び先が解けていれば呼び出し先、無ければ行自身。
      if (l.target && l.target->resolved && l.target->addr) {
        rowSymAddr_[top + y] = l.target->addr;
        if (!l.target->symbol.empty()) rowSymDesc_[top + y] = l.target->symbol;
      }
      y++;
    }
    for (; y < h; y++) clearCols(col, top + y, cols);
    return top + h;
  }

  // プロセスピッカ（:attach 無引数）: 一覧から選んで Enter でアタッチ。
  void renderPicker(int rows, int cols) {
    term_.putAt(0, 0, "\x1b[7m" + ui::fitWidth(tr_.tr(Msg::of(MsgId::UiPickerTitle)), cols) + "\x1b[0m");
    term_.putAt(0, 1, ui::fitWidth(tr_.tr(Msg::of(MsgId::UiPickerFilter)) + pickFilter_ + "\x1b[7m \x1b[0m", cols));
    term_.clearLine(2); // フィルタ行と一覧の間（残骸消し）
    auto fl = pickFiltered();
    int listTop = 3, avail = rows - listTop - 1;
    if (pickSel_ < pickTop_) pickTop_ = pickSel_;
    if (pickSel_ >= pickTop_ + avail) pickTop_ = pickSel_ - avail + 1;
    if (fl.empty()) term_.putAt(0, listTop, ui::fitWidth("  " + tr_.tr(Msg::of(MsgId::UiPickerEmpty)), cols));
    int y = 0;
    for (int i = pickTop_; i < (int)fl.size() && y < avail; i++, y++) {
      const ProcessInfo* p = fl[i];
      char pb[64]; snprintf(pb, sizeof(pb), "%6d  ", (int)p->pid);
      std::string na = p->attachable ? "" : ("  \x1b[2m" + tr_.tr(Msg::of(MsgId::UiPickerNotAttachable)) + "\x1b[0m");
      std::string body = std::string(pb) + p->name + (p->args.empty() ? "" : (" " + p->args)) + na;
      bool sel = (i == pickSel_);
      if (sel && pickHScroll_ > 0 && pickHScroll_ < (int)body.size()) body = "…" + body.substr(pickHScroll_); // 選択行だけ横スクロール
      term_.putAt(0, listTop + y, (sel ? "\x1b[7m" : "") + ui::fitWidth((sel ? "▸ " : "  ") + body, cols) + (sel ? "\x1b[0m" : ""));
    }
    for (; y < avail; y++) term_.clearLine(listTop + y);
    term_.putAt(0, rows - 1, "\x1b[2m" + ui::fitWidth(tr_.tr(Msg::of(MsgId::UiPickerHint)), cols) + "\x1b[0m");
    term_.flush();
  }

  // ブレイク編集（:be）: 選んで Space 有効⇄無効 / d 削除。
  void renderBpEdit(int rows, int cols) {
    reloadBpe(); // 操作が即反映されるよう毎フレーム引き直す
    term_.putAt(0, 0, "\x1b[7m" + ui::fitWidth(tr_.tr(Msg::of(MsgId::UiBpEditTitle)), cols) + "\x1b[0m");
    term_.clearLine(1); // 見出しと一覧の間（残骸消し）
    int listTop = 2, avail = rows - listTop - 1;
    if (bpeSel_ < bpeTop_) bpeTop_ = bpeSel_;
    if (bpeSel_ >= bpeTop_ + avail) bpeTop_ = bpeSel_ - avail + 1;
    auto lines = report_.breakpoints(bpe_); // 1 行目は見出し。本体は #id ...
    if (bpe_.empty()) term_.putAt(0, listTop, ui::fitWidth("  " + tr_.tr(Msg::of(MsgId::UiBpEditEmpty)), cols));
    int y = 0;
    for (int i = bpeTop_; i < (int)bpe_.size() && y < avail; i++, y++) {
      // breakpoints() の本体行は見出し 1 行の後に続く（lines[1..]）。
      std::string body = (i + 1 < (int)lines.size()) ? lines[i + 1] : std::string();
      bool sel = (i == bpeSel_);
      term_.putAt(0, listTop + y, (sel ? "\x1b[7m" : "") + ui::fitWidth((sel ? "▸ " : "  ") + body, cols) + (sel ? "\x1b[0m" : ""));
    }
    for (; y < avail; y++) term_.clearLine(listTop + y);
    term_.putAt(0, rows - 1, "\x1b[2m" + ui::fitWidth(tr_.tr(Msg::of(MsgId::UiBpEditHint)), cols) + "\x1b[0m");
    term_.flush();
  }

  // 対話シンボル一覧（:syms）: 絞込・並び替え・Enter でブレイク設定/解除。
  void renderSyms(int rows, int cols) {
    std::string sort = tr_.tr(Msg::of(symsSortAddr_ ? MsgId::UiSymsSortAddr : MsgId::UiSymsSortName));
    std::string title = tr_.tr(Msg::of(MsgId::UiSymsTitle).str("image", symsImage_).num("hits", (int64_t)symsHits_.size())
                                 .num("total", (int64_t)symsAll_.size()).str("sort", sort));
    term_.putAt(0, 0, "\x1b[7m" + ui::fitWidth(title, cols) + "\x1b[0m");
    term_.putAt(0, 1, ui::fitWidth(tr_.tr(Msg::of(MsgId::UiSymsFilter)) + symsFilter_ + "\x1b[7m \x1b[0m", cols));
    term_.clearLine(2);
    // いまブレイクがあるアドレス集合（● 印用）
    std::unordered_map<uint64_t, bool> bpAddr; for (const auto& b : dbg_.breakpoints()) bpAddr[b.addr] = true;
    int listTop = 3, avail = rows - listTop - 1;
    if (symsSel_ < symsTop_) symsTop_ = symsSel_;
    if (symsSel_ >= symsTop_ + avail) symsTop_ = symsSel_ - avail + 1;
    if (symsHits_.empty()) term_.putAt(0, listTop, ui::fitWidth("  " + tr_.tr(Msg::of(MsgId::UiSymsEmpty)), cols));
    int y = 0;
    for (int i = symsTop_; i < (int)symsHits_.size() && y < avail; i++, y++) {
      const SymbolEntry* e = symsHits_[i];
      std::string mark = bpAddr.count(e->addr) ? "\x1b[31m●\x1b[0m" : " ";
      char ab[24]; snprintf(ab, sizeof(ab), "0x%012llx", (unsigned long long)e->addr);
      std::string body = mark + " " + ab + "  " + e->name;
      bool sel = (i == symsSel_);
      term_.putAt(0, listTop + y, (sel ? "\x1b[7m" : "") + ui::fitWidth((sel ? "▸" : " ") + body, cols) + (sel ? "\x1b[0m" : ""));
    }
    for (; y < avail; y++) term_.clearLine(listTop + y);
    term_.putAt(0, rows - 1, "\x1b[2m" + ui::fitWidth(tr_.tr(Msg::of(MsgId::UiSymsHint)), cols) + "\x1b[0m");
    term_.flush();
  }

  int renderRegs(int col, int top, int h, int width) {
    auto rs = dbg_.registers(viewThread_);
    std::vector<std::string> cells;
    for (auto& r : rs.regs) { char b[48]; snprintf(b, sizeof(b), "%-6s=0x%016llx", r.name.c_str(), (unsigned long long)r.value); cells.push_back(b); }
    int colW = 26, ncol = std::max(1, width / colW), y = 0;
    for (size_t i = 0; i < cells.size() && y < h; ) {
      std::string line;
      for (int c = 0; c < ncol && i < cells.size(); c++, i++) line += ui::fitWidth(cells[i], colW) ;
      term_.putAt(col, top + y, ui::fitWidth(line, width)); y++;
    }
    for (; y < h; y++) clearCols(col, top + y, width);
    return top + h;
  }

  int renderBacktrace(int col, int top, int h, int cols) {
    bool focus = (focus_ == Focus::Backtrace);
    auto frames = dbg_.backtrace(viewThread_, viewThread_ != 0); // 別スレッドは軽量走査
    int visible = h - 1; if (visible < 1) visible = 1;           // 見出し 1 行を除いた表示可能行数
    btRows_ = visible;                                           // Ctrl+F/B の 1 ページ幅
    int maxTop = std::max(0, (int)frames.size() - visible);
    if (btTop_ > maxTop) btTop_ = maxTop;                        // Tab 未フォーカスでもクランプ（枠縮小/スレッド切替に追従）
    if (btTop_ < 0) btTop_ = 0;
    // 見出し: 総フレーム数を常に出す（側枠に収まらなくても「全体が何段あるか」が分かる）。
    // フォーカス中は ▶ と表示範囲 [先頭-末尾]、スクロール可否(↑↓)を示す。
    char cnt[48]; snprintf(cnt, sizeof(cnt), "backtrace %d", (int)frames.size());
    std::string title = std::string(focus ? "▶" : "") + cnt;
    if ((int)frames.size() > visible) {
      char rng[48];
      int lo = btTop_ + 1, hi = std::min((int)frames.size(), btTop_ + visible);
      snprintf(rng, sizeof(rng), "  [%d-%d]%s", lo, hi, focus ? " ↑↓" : " Tab+↑↓");
      title += rng;
    }
    term_.putAt(col, top, "\x1b[2m" + ui::fitWidth(title, cols) + "\x1b[0m");
    int y = 1;
    for (int fi = btTop_; fi < (int)frames.size() && y < h; fi++, y++) {
      term_.putAt(col, top + y, ui::fitWidth("  " + report_.frame(frames[fi]), cols));
      rowFrameAddr_[top + y] = frames[fi].pc; // この画面行＝このフレーム PC（Shift/Option/ダブルクリック対象）
    }
    for (; y < h; y++) clearCols(col, top + y, cols);
    return top + h;
  }

  void renderBottom(int rows, int cols) {
    std::string line;
    JobStatus js = dbg_.job();
    if (js.showing) // 重い全イメージ探索中は進捗＋ESC 中止を出す（UI は固まらない）
      line = "\x1b[33m" + tr_.tr(Msg::of(MsgId::UiSearchProgress).num("done", js.done).num("total", js.total)) + "\x1b[0m";
    else if (cmdMode_) { // ":" ＋ cmdline。カーソル位置のセルを反転（末尾なら空白を反転）
      int cur = cmdCursor_; if (cur < 0) cur = 0; if (cur > (int)cmdline_.size()) cur = (int)cmdline_.size();
      std::string before = cmdline_.substr(0, cur);
      std::string at = (cur < (int)cmdline_.size()) ? cmdline_.substr(cur, 1) : " ";
      std::string after = (cur < (int)cmdline_.size()) ? cmdline_.substr(cur + 1) : "";
      line = ":" + before + "\x1b[7m" + at + "\x1b[0m" + after;
    } else if (!hoverStatus_.empty()) line = hoverStatus_; // ホバー中はシンボル情報を優先（status_ は温存）
    else line = status_;
    term_.putAt(0, rows - 1, ui::fitWidth(line, cols));
  }

  void renderOverlay(int rows, int cols) {
    std::string title = overlay_.empty() ? "" : overlay_[0];
    term_.putAt(0, 0, "\x1b[33m" + ui::fitWidth(title + "   \x1b[2m" + tr_.tr(Msg::of(MsgId::UiPagerHint)), cols) + "\x1b[0m");
    int avail = rows - 2, y = 0;
    for (; y < avail; y++) {
      int idx = 1 + overlayTop_ + y;
      term_.putAt(0, 1 + y, idx < (int)overlay_.size() ? ui::fitWidth(overlay_[idx], cols) : std::string(""));
    }
    term_.clearLine(rows - 1);
    term_.flush();
  }

  Debugger dbg_;
  Translator tr_;
  CommandInterpreter interp_;
  TuiSink sink_;
  ui::TextReport report_;
  ui::Terminal term_;
  SubscriptionId sub_ = 0;

  enum class Mode { Normal, Picker, BpEdit, Syms }; // 全画面の対話モード
  Mode mode_ = Mode::Normal;
  enum class Focus { Disasm, Threads, Backtrace }; // ↑↓ の対象（Tab で巡回）
  Focus focus_ = Focus::Disasm;
  ThreadId viewThread_ = 0;  // 表示中スレッド（0=停止スレッド）。他スレッドの reg/逆アセ/bt を覗く
  int threadSel_ = 0;        // スレッド一覧の選択位置
  int btTop_ = 0;            // backtrace 枠のスクロール位置（Focus::Backtrace 時に ↑↓ で移動）
  int disasmRows_ = 1, btRows_ = 1, threadRows_ = 1; // 直近に描画した各枠の可視行数（Ctrl+F/B の 1 ページ幅）
  int dPaneA_ = -1, dPaneB_ = -1, tPaneA_ = -1, tPaneB_ = -1, bPaneA_ = -1, bPaneB_ = -1; // 各枠の画面行範囲 [A,B)（ホイール対象の判定用）
  int dColL_ = 0, dColR_ = 1 << 30; // 逆アセ枠の列範囲 [L,R)（2 カラム時に右のレジスタ列クリックを逆アセと誤認しないため。既定=全幅）

  bool quit_ = false, cmdMode_ = false;
  std::string cmdline_, status_;
  int cmdCursor_ = 0; // コマンド入力のテキストカーソル位置（cmdline_ への挿入添字 0..len）
  std::vector<std::string> overlay_; int overlayTop_ = 0;
  int lastViewKind_ = -1; // 直近に描画したビュー種別（通常/overlay/picker/bpedit/syms）。遷移検出で選択/ホバーを消す。
  uint64_t cursor_ = 0; // 逆アセンブル枠の選択カーソル（0 = PC 追従＝PC をカーソルとする）。b キーの対象。
  uint64_t dTop_ = 0;   // 逆アセンブル表示の先頭アドレス（0 = PC 追従＝PC を先頭とする）。カーソルとは別（v1 g_disasmTop）。
  std::vector<uint64_t> dTrail_; // 下スクロールで通過した表示先頭の境界列（v1 g_disasmTrail）。上スクロールで pop し正確に逆再生する。
  int insnStep_ = 0;    // 命令の最小刻み（arm64=4 / x86=1）。遅延取得でキャッシュ（0=未取得）。
  bool baseRel_ = false; // 逆アセンブルのアドレスをイメージ先頭相対で表示（:baseoff）
  std::string anchorExpr_; uint64_t anchorVal_ = 0; bool anchorValid_ = false; // :anchor（式±off 表示）
  bool autoFuncRel_ = true; // 既定 ON: TEXT の命令を関数相対 func+0xNN で表示（lldb <+N> 相当。:anchor off で解除）
  int layout_ = 0;       // 0=標準 / 1=コード広め / 2=逆アセンブルのみ / 3=レジスタ重視（l で巡回）
  bool showBytes_ = false; // 逆アセンブル行に生バイト列を併記（d でトグル。既定 OFF）
  std::unordered_map<RequestId, UiAction> pending_;

  // :x（式なし）の継続位置。継続を持つのは L3（CommandInterpreter.cpp hExamine 参照）。
  std::string lastExSpec_; uint64_t lastExAddr_ = 0; bool haveLastEx_ = false;
  // :x オーバレイのアドレスナビ（v1 g_xActive / g_xNavByAddr）。画面いっぱいだと静的バッファは
  // スクロールできないので、矢印/ページでアドレス自体を動かして読み直す。
  bool xActive_ = false;      // 表示中オーバレイが :x の結果（Enter で続き）
  bool xNav_ = false;         // 数値/クラシックダンプ（矢印=1 行・ページ=1 画面でアドレス移動）
  uint64_t xCurAddr_ = 0;     // 現在表示している先頭アドレス
  int xRowBytes_ = 16;        // 1 行ぶんのバイト数
  int xPageBytes_ = 64;       // 1 画面ぶんのバイト数
  // プロセスピッカ（:attach 無引数）
  std::vector<ProcessInfo> pick_; std::string pickFilter_; int pickSel_ = 0, pickTop_ = 0, pickHScroll_ = 0;
  // ブレイク編集（:be）
  std::vector<BreakpointInfo> bpe_; int bpeSel_ = 0, bpeTop_ = 0;
  // 対話シンボル一覧（:syms）
  std::vector<SymbolEntry> symsAll_; std::vector<const SymbolEntry*> symsHits_;
  std::string symsImage_, symsFilter_; bool symsSortAddr_ = true; int symsSel_ = 0, symsTop_ = 0;
  // マウス: 逆アセンブル画面の各行→命令アドレス（クリックでカーソル移動）
  std::unordered_map<int, uint64_t> rowAddr_;      // 画面行→命令アドレス（逆アセ枠。クリック対象）
  std::unordered_map<int, uint64_t> rowFrameAddr_; // 画面行→フレーム PC（backtrace 枠。クリック対象）
  std::unordered_map<int, uint64_t> rowSymAddr_;   // 画面行→Shift/Option クリックの対象（call 行なら呼び出し先）
  std::unordered_map<int, std::string> rowSymDesc_; // 画面行→その対象の表示名（ジャンプ案内用。無ければ空）
  bool selecting_ = false, selMoved_ = false; int selR0_ = 0, selC0_ = 0, selR1_ = 0, selC1_ = 0; // ドラッグ選択
  int downMods_ = 0;                               // 押下時の修飾（bit2=Shift / bit3=Option / bit4=Ctrl）
  int hoverRow_ = -1, hoverC0_ = 0, hoverC1_ = -1; // 現在ホバー下線中の語の位置（再計算抑制の比較用）
  std::string hoverStatus_;                        // ホバー語のシンボル情報（ステータス行に出す。空なら通常 status_）
  int lastClickRow_ = -1;                          // 直近クリック行（ダブルクリック判定）
  std::chrono::steady_clock::time_point lastClickAt_{}; // 直近クリック時刻
};

} // namespace

int main(int argc, char** argv) {
  std::vector<std::string> target; bool noAutocmd = false;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    if (a == "-h" || a == "--help") { fputs("ta2tui [pid | パス [引数...]] [--no-autocmd]   対話 TUI（自作プログラム専用。要 root）\n", stdout); return 0; }
    if (a == "--no-autocmd") { noAutocmd = true; continue; } // dylib ロード時 .ta2cmd 自動適用を無効化
    target.push_back(a);
  }
  if (geteuid() != 0) { fprintf(stderr, "root 権限で実行してください\n"); return 1; }

  if (pipe(g_wakePipe) == 0) { fcntl(g_wakePipe[0], F_SETFL, O_NONBLOCK); fcntl(g_wakePipe[1], F_SETFL, O_NONBLOCK); }
  struct sigaction sa; memset(&sa, 0, sizeof(sa)); sa.sa_handler = onWinch; sigemptyset(&sa.sa_mask); sa.sa_flags = SA_RESTART;
  sigaction(SIGWINCH, &sa, nullptr);

  std::vector<std::string> initial;
  if (!target.empty()) {
    bool isPid = !target[0].empty(); for (char ch : target[0]) if (ch < '0' || ch > '9') isPid = false;
    if (isPid) initial.push_back("attach " + target[0]);
    else { std::string r = "run"; for (auto& t : target) r += " " + t; initial.push_back(r); }
  }

  TuiApp app;
  if (noAutocmd) app.setAutocmd(false);
  return app.run(initial);
}
