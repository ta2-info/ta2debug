// ta2debug の対話 TUI（最小構成）。
//   起動 → :attach <pid> → :b <hexaddr> → ブレイクで停止 → s / n / c でステップ・継続 → :q
// 入力はスレッドで読み、例外（停止）は Session から EventQueue 経由でメインに届く。
// 描画はメインスレッドだけが行う。アーキ依存は Arch に閉じているので arm64 でも同じ。
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

#include "app/EventQueue.h"
#include "app/Expression.h"
#include "core/Session.h"
#include "core/BreakpointStore.h"
#include "core/Disassembler.h"
#include "core/ProcessList.h"
#include "core/Unwind.h"
#include "ui/Terminal.h"
#include "ui/Layout.h"

using namespace ta2;

namespace {

Terminal g_term;
EventQueue g_queue;
Session g_session(g_queue);

// 端末リサイズ(SIGWINCH)通知用の self-pipe。シグナルハンドラからは async-signal-safe な
// write() だけを行い、入力スレッドが poll() で拾って Event::Resize をキューへ積む
// （キューは mutex なのでハンドラから直接 push できない）。
int g_winchPipe[2] = {-1, -1};
void onSigwinch(int) {
  if (g_winchPipe[1] >= 0) { char b = 1; ssize_t r = write(g_winchPipe[1], &b, 1); (void)r; }
}

enum class UiState { Idle, Running, Stopped };
UiState g_state = UiState::Idle;

std::string g_cmdline;
bool g_cmdMode = false;
int g_cmdCursor = 0; // コマンド入力行の挿入位置（g_cmdline 内のバイト添字 0..size）。←→/クリックで移動し、入力は挿入
std::string g_message; // 最下行の通知

bool g_interactive = true; // TUI か（false=バッチ。イベントループが無いのでジョブは同期実行）

// dylib ロード時に UUID のコマンドファイル（~/Library/Application Support/ta2debug/commands/<UUID>.ta2cmd）
// を自動適用するか（既定 ON。--no-autocmd / :autocmd off で無効）。
bool g_autocmd = true;
std::set<std::string> g_autocmdSeen;   // 適用済みイメージ（UUID hex。無ければパス）。二重適用を防ぐ
bool g_autocmdRunning = false;         // 再入防止（.ta2cmd 内コマンドが再評価を誘発しても無限ループしない）
// true の間は式評価を（TUI でも）同期で行う。autocmd をロード時の内部停止中に適用する際、シンボル解決が
// 非同期だと設置前に cont してしまい（dylib のコードが先に走り）ブレイクを取りこぼすので、同期で張り切る。
bool g_forceSyncEval = false;

// バッチ: 対象が意図せず終了/クラッシュしたときにスクリプトを打ち切るか（既定は打ち切らない）。
// onexit コマンド（スクリプト内）または CLI の --stop-on-exit で true にする。
bool g_batchStopOnExit = false;

// バッチ: スクリプト全体の実行時間上限（タイマー）。意図しない無限ループで停止待ちが
// 永久に返ってこない事態を区切るための安全弁。0=無制限。timeout コマンド（スクリプト内）
// または CLI の --timeout <秒> で設定する。期限を過ぎて停止待ちが続いていたら、対象を
// 強制割り込み停止して現在位置を報告し、スクリプトを打ち切る（終了コード 124）。
long g_batchTimeoutMs = 0;                               // 上限(ms)。0=無制限
bool g_batchTimeoutArmed = false;                        // タイマー起動済みか
std::chrono::steady_clock::time_point g_batchDeadline;   // 起動済みなら期限
bool g_batchTimedOut = false;                            // タイムアウトで打ち切った
void batchArmTimeout() {                                 // 現時刻から上限ぶんの期限を張る
  if (g_batchTimeoutMs > 0) {
    g_batchDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(g_batchTimeoutMs);
    g_batchTimeoutArmed = true;
  } else {
    g_batchTimeoutArmed = false;
  }
}

// ---- 非同期シンボル式評価ジョブ ----
// b/bh/w/sym などのシンボル式評価は、既定ライブラリ／主実行ファイルに無い名前だと
// 全ロード済みイメージを横断して探す。cold では各イメージの symtab 読込が重く、
// メインスレッドで同期実行すると UI が固まる。そこで別スレッドで評価し、メインは
// イベントループに留まって再描画・入力を続ける。重い探索に入ったときだけ進捗を出し、
// ESC で中止できる。速い評価（主/既定で見つかる）は進捗を出さずそのまま完了する。
std::thread g_jobThread;
std::atomic<bool> g_jobRunning{false};  // ワーカ走行中（完了イベント処理まで true）
std::atomic<bool> g_jobCancel{false};   // ESC による中止要求
std::atomic<bool> g_jobShowing{false};  // 進捗表示を出す段階か（＝重い全画像探索に入った）
std::atomic<int> g_jobDone{0};          // 探索済みイメージ数
std::atomic<int> g_jobTotal{0};         // 探索対象イメージ総数
// 評価結果（JobDone をメインで処理する時のみ参照。ワーカ完了後に読むので同期は不要）。
bool g_jobOk = false; uint64_t g_jobAddr = 0; std::string g_jobErr;
std::function<void(bool, uint64_t, const std::string&)> g_jobApply; // 結果適用（メインで実行）

// ---- c（continue）予約再開 ----
// シンボル探索ジョブ中に c を押すと、いま cont すると張り終える前に対象が走り去ってしまう。
// そこで即再開せず「予約」し、ジョブ完了時に「要求が成功し、対象がまだ停止中」のときだけ
// 再開する。失敗（式エラー／設置失敗／未ロード予約）・ESC 中止・待機中の別停止では予約を取消し、
// 理由を表示して停止のまま残す（＝勝手に走らせない）。TUI 専用。1 ジョブずつ直列なので予約も 1 件。
bool g_resumeReserved = false;
// 直近ジョブの bp 設置結果: -1=bp 設置系ジョブでない / 0=設置に至らなかった / 1=設置成功。
// b/bh/tb/tbh/w のラムダが設定し、JobDone が予約再開の可否判定に使う（0 は再開しない）。
int g_jobBpOutcome = -1;

// 入力スレッドが矢印キー（ESC[A など）を 1 つの合成コードに畳んで流す。これによりハンドラ側は
// ESC 列を自前で組み立てる必要が無くなり、ESC 単独は即座に 27 として届く（反応が遅れない）。
// 値はバイト（0..255）・マウスボタンコードと衝突しない範囲にする。
enum { KEY_UP = 0x1000, KEY_DOWN = 0x1001, KEY_LEFT = 0x1002, KEY_RIGHT = 0x1003 };

// 参照コマンド（reg/x/img など）の複数行出力オーバレイ。空でなければ本体の上に重ねて表示する。
// ページャ風にスクロール／ページ送りでき、ESC・q で閉じる。
std::vector<std::string> g_output;
std::string g_outputTitle;
int g_outputTop = 0;           // オーバレイのスクロール先頭行（新しい出力で 0 に戻す）
int g_ovEsc = 0;               // オーバレイ内のエスケープ列: 0=なし,1=ESC,2=ESC[

// :x のアドレス継続。直近の examine を覚えておき、オーバレイ表示中の Enter で続きを表示する。
bool g_xActive = false;        // いま表示中のオーバレイが :x の結果か（Enter で継続可）
bool g_xHasLast = false;       // 一度でも :x を実行したか（引数なし :x で続きを表示）
std::string g_xSpec;           // 書式指定（空なら従来の 16 進ダンプ）
int g_xClassicBytes = 64;      // 従来ダンプのバイト数
uint64_t g_xNextAddr = 0;      // 次に表示する開始アドレス
// :x オーバレイの「アドレスナビ」: 矢印で 1 行ぶん・Ctrl+F/B で 1 画面ぶん表示アドレスを前後させ、
// その都度メモリを読み直す（画面いっぱい表示だとバッファ内スクロールは無反応になるため）。
// 16進ダンプ・数値書式のときだけ有効。文字列(s)・逆アセンブル(i)は従来どおり Enter で続き。
uint64_t g_xCurAddr = 0;       // いま表示している先頭アドレス（ナビの基準）
int g_xRowBytes = 16;          // 1 行ぶんのバイト数（矢印の移動量）
int g_xPageBytes = 64;         // 1 画面ぶんのバイト数（Ctrl+F/B・Enter の移動量）
bool g_xNavByAddr = false;     // アドレスナビが有効な表示か

// :syms の対話オーバレイ。キーワードを打つとその場で曖昧（部分列）フィルタし、Tab で並び順
// （アドレス順 ↔ 名前順）を切り替える。全シンボルは一度だけ取り出して（遅延デマングル込み）
// キャッシュし、打鍵ごとは文字列照合＋並べ替えだけにして固まらないようにする。バッチ(非対話)は
// 従来どおり一括出力なのでこのモードには入らない。
// name=表示名（デマングル済み）。lname/lmangled=照合用に小文字化した表示名とマングル名。
// 曖昧（部分列）照合はこの 2 つを「連結せず別々に」当てる（連結すると境界をまたいで同じ文字が
// 二重に現れ、"appl" が p を 1 つしか持たない名前にも誤ってヒットするため）。
// custom=ユーザ自身が付けた注釈（独自定義シンボル）。元からあるシンボル表のものと区別して印を付ける。
struct SymEntry { uint64_t addr; std::string name; std::string lname; std::string lmangled; bool custom; };
bool g_symsActive = false;             // いま表示中のオーバレイが :syms の対話一覧か
std::vector<SymEntry> g_symsAll;       // 対象イメージの全シンボル（表示名はデマングル済み・照合用に小文字化）
std::string g_symsFilter;              // 現在の絞り込みキーワード（編集可能）
int g_symsSort = 0;                    // 0=アドレス順, 1=名前順（昇順）
bool g_symsShowCustom = true;          // 独自定義（注釈）を一覧に含めるか（Ctrl+E で切替）
std::string g_symsImgName;             // 見出し用の対象イメージ名
std::vector<const SymEntry*> g_symsHits; // 現在の絞り込み・並び替え後に表示しているシンボル（選択・ブレイク用）
std::vector<int> g_symsSymLine;        // g_symsHits[i] の先頭が g_output の何行目か（スクロール追従用）
std::vector<int> g_symsLineSym;        // g_output の各行が g_symsHits の何番か（-1=該当なし。選択ハイライト用）
int g_symsSel = 0;                     // 選択中シンボル（g_symsHits の索引）。Enter でここにブレイク

// auto（興味のある命令まで自動継続）。g_autoMask のビット: 1=call, 2=syscall, 4=ret。0 で無効。
// ret 対象時は ret を介さない関数脱出（pop %rbp の次が ret でない＝末尾呼び出し等）でも止める。
// 停止のたびに、現命令が該当すれば止め、そうでなければ自動で単一ステップを続ける。
int g_autoMask = 0;
long g_autoSteps = 0;              // 今回の auto で踏んだステップ数
const long kAutoMax = 2000000;     // 暴走防止の上限

// 停止位置の命令種別（auto 判定用）。ブレイク命令バイトは元に戻して判定。
InsnKind kindAtPc(uint64_t pc) {
  uint8_t code[16] = {}; size_t got = 0;
  if (!g_session.target().readMemory(pc, code, sizeof(code), &got) || !got) return InsnKind::Other;
  g_session.maskBreakpoints(pc, code, got);
  Disassembler dis(g_session.arch());
  auto in = dis.disasm(code, got, pc, 1);
  return in.empty() ? InsnKind::Other : in[0].kind;
}

// pc の命令がフレーム解体（pop %rbp / ldp x29,x30,…）で、かつ「直後の命令が ret でない」なら true。
// 通常のエピローグ（pop %rbp ; retq）は ret 側で止まるので対象外。末尾呼び出し（pop %rbp ; jmp）など、
// ret を介さず関数を抜ける出口を auto で捕まえるのに使う。次命令が読めない場合も「ret でない」とみなす。
bool frameTeardownTailAt(uint64_t pc) {
  uint8_t code[16] = {}; size_t got = 0;
  if (!g_session.target().readMemory(pc, code, sizeof(code), &got) || !got) return false;
  g_session.maskBreakpoints(pc, code, got);
  Disassembler dis(g_session.arch());
  auto in = dis.disasm(code, got, pc, 2);
  if (in.empty() || !g_session.arch().isFrameTeardown(in[0].mnemonic, in[0].opStr)) return false;
  return in.size() < 2 || in[1].kind != InsnKind::Return; // 次が ret でなければ出口とみなす
}

// レイアウト設定（l/L で切替、1/2/3 で表示切替、0 で全表示）
int g_layout = 0;
bool g_showReg = true, g_showBt = true, g_showTh = true;

// ブレイク中のナビゲーション（TUI のみ。バッチは使わない）。
// フォーカス: 逆アセンブル（↑↓ でコードをスクロール）か スレッド選択（↑↓ でスレッド切替）。Tab で切替。
enum class Focus { Disasm, Threads };
Focus g_focus = Focus::Disasm;
int g_mainEsc = 0;             // メイン画面のエスケープ列: 0=なし,1=ESC,2=ESC[
uint64_t g_disasmTop = 0;      // 逆アセンブル表示の先頭アドレス（追従解除時に有効）
bool g_disasmFollow = true;    // true=常に現在 PC を先頭に追従
std::vector<uint64_t> g_disasmTrail; // 前方スクロールで通過した先頭アドレス履歴（後方で正確に戻す）
int g_disasmHeight = 16;       // 直近の逆アセンブル領域の行数（ページ送り量に使う）
uint64_t g_curAddr = 0;        // 逆アセンブル枠の選択カーソル（0=未選択=PC 追従）。↑↓で移動し b キーの対象になる。
// 今フレームに描いた命令行。クリック位置→アドレス解決、カーソル可視判定、修飾キー＋クリックの
// 「呼び出し先シンボルへジャンプ/ブレイク」に使う。
struct VisInsn { int row; uint64_t addr; bool hasCall; uint64_t callTarget; };
std::vector<VisInsn> g_visInsns;
uint64_t g_visFirstAddr = 0, g_visLastAddr = 0;  // 可視命令の先頭/末尾アドレス（カーソルが枠外に出たら追従スクロール）
int g_disasmColL = -1, g_disasmColR = -1;        // 逆アセンブル枠の桁範囲[左,右)（0 始まり）。マウス click の枠内判定に使う
bool g_baseRelative = false;   // 逆アセンブルのアドレスを「イメージ先頭からの相対値」で表示（既定=実アドレス）
// アンカー相対アドレス表示（:anchor）。設定中は絶対アドレスを「<式>±0xNN」で表示する（生アドレスは置換）。
// 式は停止ごとに 1 回評価してキャッシュ（$rdi 等のレジスタは停止のたび追従）。空＝無効（従来の生アドレス）。
std::string g_anchorExpr;      // アンカー式（表示名も兼ねる）。空=無効
bool g_anchorValid = false;    // この停止でアンカーを評価できたか
uint64_t g_anchorVal = 0;      // 評価値
// 絶対アドレスの整形。アンカー無効なら従来どおり 0x… を digits 桁ゼロ詰め（digits=0 で詰めなし）。
// アンカー有効なら「式+0xNN」/「式-0xNN」。生アドレス列はこれを通して差し替える。
std::string fmtAddr(uint64_t addr, int digits = 0) {
  char b[128];
  if (g_anchorValid) {
    if (addr >= g_anchorVal) snprintf(b, sizeof(b), "%s+0x%llx", g_anchorExpr.c_str(), (unsigned long long)(addr - g_anchorVal));
    else                     snprintf(b, sizeof(b), "%s-0x%llx", g_anchorExpr.c_str(), (unsigned long long)(g_anchorVal - addr));
  } else {
    snprintf(b, sizeof(b), "0x%0*llx", digits, (unsigned long long)addr);
  }
  return b;
}
int g_threadSel = 0;           // スレッド一覧の選択位置
thread_act_t g_viewThread = 0; // 表示中スレッド（0=停止スレッド）。他スレッドのレジスタ/逆アセンブルを見る用
std::vector<uint8_t> g_viewBuf; // 非停止スレッド表示用の一時スレッド状態

// プロセス選択（:attach を pid 無しで実行したとき）
bool g_pickerMode = false;
std::vector<ProcessInfo> g_procs;
std::string g_pickFilter;
int g_pickSel = 0;      // 絞り込み後リストの選択位置
int g_pickTop = 0;      // スクロール先頭（絞り込み後インデックス）
int g_pickHScroll = 0;  // 選択行の横スクロール量（表示桁。選択移動・フィルタ変更で 0 に戻す）
int g_escState = 0;     // ピッカー内のエスケープ列: 0=なし, 1=ESC, 2=ESC[

// ブレイクポイント編集オーバレイ（:be / e キー）。デバッガが認識しているブレイクを一覧し、
// 選択して 削除／有効無効／Soft⇄Hard 切替、HW ウォッチの条件（アドレス・サイズ・アクセス）を編集する。
bool g_bpEditMode = false;
int g_bpSel = 0;        // 選択中のブレイク（list() の添字）
int g_bpTop = 0;        // スクロール先頭
int g_bpEsc = 0;        // エスケープ列: 0=なし,1=ESC,2=ESC[
bool g_bpInput = false; // アドレス入力サブモード中か
std::string g_bpInputBuf; // アドレス入力バッファ（16 進）
std::string g_bpEditMsg;  // 編集オーバレイ下部の一時メッセージ

uint64_t parseNum(const std::string& s) { return strtoull(s.c_str(), nullptr, 0); }

using layout::PaneRect;

// 領域に見出し＋行を描く（はみ出す行は "…ほか N 行"、余りは空白）
void drawPane(const PaneRect& p, const std::string& title, const std::vector<std::string>& lines) {
  if (!p.visible) return;
  int cap = p.height - 1;
  bool overflow = (int)lines.size() > cap && cap > 0;
  for (int y = 0; y < p.height; y++) {
    std::string text;
    if (y == 0) text = "\x1b[33m" + title + "\x1b[0m"; // 見出し（黄）
    else if (overflow && y == p.height - 1)
      text = "\x1b[2m…ほか " + std::to_string((int)lines.size() - (cap - 1)) + " 行\x1b[0m";
    else if (y - 1 < (int)lines.size()) text = lines[y - 1];
    g_term.putAt(p.col, p.row + y, layout::fitWidth(text, p.width));
  }
}

// 逆アセンブル領域（関数ラベル・現在行反転・call 先名）
// 表示中スレッド（g_viewThread、0=停止スレッド）のレジスタ状態。バッチ・未選択時は停止スレッド。
const uint8_t* viewStateData() {
  if (!g_viewThread || g_viewThread == g_session.stopThread()) return g_session.stopState().data();
  g_viewBuf.assign(g_session.arch().threadStateCount() * sizeof(natural_t), 0);
  if (!g_session.target().getThreadState(g_viewThread, g_viewBuf.data())) return g_session.stopState().data();
  return g_viewBuf.data();
}
uint64_t viewPc() { return g_session.arch().pc(viewStateData()); }
bool viewingStopThread() { return !g_viewThread || g_viewThread == g_session.stopThread(); }

// 表示中スレッドのレジスタ状態をコピーして返す（Expression::setRegState 用）。$reg 評価が
// 表示中スレッドに追従するように。別スレッド評価に渡せるよう「値」で持つ。停止していなければ空
//（式側は停止中のみ $reg を読むので、その場合は未設定＝停止スレッドにフォールバックで無害）。
std::vector<uint8_t> viewRegSnapshot() {
  if (!g_session.isAttached() || !g_session.stopped()) return {};
  const uint8_t* p = viewStateData();
  size_t n = g_session.arch().threadStateCount() * sizeof(natural_t);
  return std::vector<uint8_t>(p, p + n);
}

// アンカー式を（停止ごとに 1 回）評価して値をキャッシュする。停止時に呼ぶ。
void refreshAnchor() {
  g_anchorValid = false;
  if (g_anchorExpr.empty() || !g_session.isAttached() || !g_session.stopped()) return;
  Expression ex(g_session); ex.setRegState(viewRegSnapshot());
  uint64_t v = 0; std::string e;
  if (ex.eval(g_anchorExpr, v, e)) { g_anchorVal = v; g_anchorValid = true; }
}

// このアーキの命令が arm64（4 バイト固定長）かどうか。逆アセンブル用バッファの見積りや
// 上移動の最小刻み（arm64=4 / x86=1）に使う。
static bool archIsArm64(Arch& a) { return std::strcmp(a.name(), "arm64") == 0; }
// 1 命令の最大バイト数（x86=15 / arm64=4）。高さ p.height を賄うバッファ長の見積りに使う。
static size_t archInsnMaxLen(Arch& a) { return archIsArm64(a) ? 4 : 15; }

// top の直前の命令の先頭アドレス（x86 可変長のための後方探索）。見つからなければ top-1。
// top の n 命令前のアドレスを返す。x86 は可変長で後方デコードが曖昧なので、
// 手前から前方デコードして top にちょうど揃う命令列を探し、その n 個前を返す
// （前方の実境界を再現するので「前方へ n → 後方へ n」が元に戻る）。見つからなければ top。
uint64_t disasmBack(uint64_t top, int n) {
  if (n <= 0) return top;
  Disassembler dis(g_session.arch());
  const size_t kMaxLen = 15;                 // x86 命令の最大長
  size_t window = (size_t)n * kMaxLen + 32;  // n 命令を確実に含む手前幅
  for (size_t slack = 0; slack <= 24; slack++) { // 開始位置を 1 byte ずつずらし top に同期する並びを探す
    uint64_t start = top - (uint64_t)(window + slack);
    size_t len = window + slack + kMaxLen; std::vector<uint8_t> buf(len, 0); size_t got = 0;
    if (!g_session.target().readMemory(start, buf.data(), len, &got) || got < window) continue;
    g_session.maskBreakpoints(start, buf.data(), got);
    auto insns = dis.disasm(buf.data(), got, start, 4096);
    int topIdx = -1;
    for (int i = 0; i < (int)insns.size(); i++) {
      if (insns[i].address == top) { topIdx = i; break; }  // top が境界として現れた＝同期した
      if (insns[i].address > top) break;                   // top を跨いだ＝ずれている。slack を変えて再試行
    }
    if (topIdx >= 0) return insns[std::max(0, topIdx - n)].address;
  }
  return top; // 同期できない異常時は動かさない
}

// 間接 call/jmp（例 callq *%rax、jmp *(%rax,%rcx,8)、callq *0x10(%rip)）の飛び先を、
// 指定スレッド状態 state のレジスタ（必要なら対象メモリ）から解く。解けたら out に入れて true。
// Reg: レジスタ値そのもの。Mem: 実効アドレス base+index*scale+disp に入っているポインタ。
// アーキ依存は Arch::readRegisterByName に委ねるので x86/arm64 共通。
bool resolveIndirectTarget(const Insn& in, const uint8_t* state, uint64_t& out) {
  Arch& a = g_session.arch();
  if (in.branchOp == BranchOp::Reg) {
    return a.readRegisterByName(state, in.baseReg, out); // 飛び先 = レジスタ値
  }
  if (in.branchOp == BranchOp::Mem) {
    uint64_t ea = (uint64_t)in.branchDisp;
    if (!in.baseReg.empty()) {
      uint64_t bv;
      if (in.baseReg == "rip" || in.baseReg == "pc") bv = in.address + in.size; // RIP 相対は次命令基準
      else if (!a.readRegisterByName(state, in.baseReg, bv)) return false;
      ea += bv;
    }
    if (!in.indexReg.empty()) {
      uint64_t iv;
      if (!a.readRegisterByName(state, in.indexReg, iv)) return false;
      ea += iv * (uint64_t)(in.branchScale ? in.branchScale : 1);
    }
    uint64_t ptr = 0; size_t got = 0; // 実効アドレスに入っているポインタが飛び先
    if (!g_session.target().readMemory(ea, &ptr, sizeof(ptr), &got) || got < sizeof(ptr)) return false;
    out = ptr; return true;
  }
  return false;
}

// pc が call 命令なら、飛び先（直値 or 間接解決）を求めて文字列引数を解読（dlsym/strcmp 等）。
// 該当しなければ空。引数レジスタを読むので state は停止スレッドの状態であること。
std::string callAnnotationAt(uint64_t pc, const uint8_t* state) {
  uint8_t code[16] = {}; size_t got = 0;
  if (!g_session.target().readMemory(pc, code, sizeof(code), &got) || !got) return std::string();
  g_session.maskBreakpoints(pc, code, got);
  Disassembler dis(g_session.arch());
  auto in = dis.disasm(code, got, pc, 1);
  if (in.empty() || in[0].kind != InsnKind::Call) return std::string();
  uint64_t tgt = 0;
  if (in[0].hasCallTarget) tgt = in[0].callTarget;
  else if (in[0].indirect) { if (!resolveIndirectTarget(in[0], state, tgt)) return std::string(); }
  else return std::string();
  return g_session.describeCallArgs(tgt);
}

void drawDisassembly(const PaneRect& p) {
  if (!p.visible) { g_disasmColL = g_disasmColR = -1; return; }
  g_disasmHeight = p.height;                               // ページ送り量に使う
  g_disasmColL = p.col; g_disasmColR = p.col + p.width;    // マウス click の枠内判定に使う桁範囲
  Arch& a = g_session.arch();
  uint64_t pc = viewPc();                                  // 表示中スレッドの現在命令（反転表示の対象）
  uint64_t start = g_disasmFollow ? pc : g_disasmTop;      // 表示の先頭（スクロール中は追従解除）
  // ペイン高さぶんの命令を確実に賄えるバイト数を読む。固定 512B だと背の高いペインや長い命令で
  // 足りず、下が空白になっていた（原因B）。arm64=4B×高さ、x86=15B×高さ ＋ 余白。
  size_t need = (size_t)p.height * archInsnMaxLen(a) + 32;
  std::vector<uint8_t> code(need, 0); size_t got = 0;
  g_session.target().readMemory(start, code.data(), need, &got);
  g_session.maskBreakpoints(start, code.data(), got);
  Disassembler dis(a);
  const Image* img = g_session.images().byAddress(start);
  auto insns = dis.disasm(code.data(), got, start, p.height);
  int y = 0;
  g_visInsns.clear(); g_visFirstAddr = g_visLastAddr = 0; // この描画で見えている命令行を記録し直す
  uint64_t lastFunc = 0; bool haveLast = false;
  std::string lastSrcFile; int lastSrcLine = -1;
  for (size_t i = 0; i < insns.size() && y < p.height; i++) {
    const Symbol* fn = img ? g_session.symbols().byAddress(*img, insns[i].address) : nullptr;
    if (fn && (!haveLast || lastFunc != fn->addr)) {
      g_term.putAt(p.col, p.row + y++, layout::fitWidth("\x1b[36m" + g_session.symbols().displayName(*fn) + ":\x1b[0m", p.width));
      if (y >= p.height) break;
    }
    haveLast = fn != nullptr; lastFunc = fn ? fn->addr : 0;
    // ソース行（dSYM の DWARF 行情報）。行が変わった所に淡色で挿入（lldb 風）。
    SourceLoc loc;
    if (g_session.sourceLineFor(insns[i].address, loc) && (loc.line != lastSrcLine || loc.file != lastSrcFile)) {
      lastSrcFile = loc.file; lastSrcLine = loc.line;
      std::string head = loc.file + ":" + std::to_string(loc.line);
      std::string t = loc.text; size_t a0 = t.find_first_not_of(" \t"); if (a0 != std::string::npos) t = t.substr(a0); else t.clear();
      std::string sl = head + (t.empty() ? "" : ("  " + t));
      g_term.putAt(p.col, p.row + y++, layout::fitWidth("\x1b[2m" + sl + "\x1b[0m", p.width));
      if (y >= p.height) break;
    }
    char off[24] = "";
    if (fn) snprintf(off, sizeof(off), "+0x%llx", (unsigned long long)(insns[i].address - fn->addr));
    // アンカー設定時は「式±0xNN」、そうでなければ baseoff（イメージ先頭相対）/実アドレス。
    uint64_t dispAddr = (g_baseRelative && img) ? (insns[i].address - img->loadAddr) : insns[i].address;
    std::string adisp = g_anchorValid ? fmtAddr(insns[i].address) : ("0x" + [&]{ char h[16]; snprintf(h, sizeof(h), "%010llx", (unsigned long long)dispAddr); return std::string(h); }());
    char line[256];
    // 先頭 2 桁はブレイク印の溝（SW: ●有効/○無効、HW: ◆有効/◇無効）。アドレスはその後ろから。
    snprintf(line, sizeof(line), "  %s %-7s %-7s %s", adisp.c_str(),
             off, insns[i].mnemonic.c_str(), insns[i].opStr.c_str());
    std::string s(line);
    if (insns[i].hasCallTarget) { std::string t = g_session.symbolName(insns[i].callTarget); if (!t.empty()) s += "  ; " + t; }
    bool cur = insns[i].address == pc;
    bool sel = (g_curAddr != 0) && (insns[i].address == g_curAddr); // 選択カーソル行（PC とは別）
    if (cur && viewingStopThread() && insns[i].kind == InsnKind::Syscall) { // これから呼ぶシステムコールを注釈
      std::string sc = g_session.syscallAtStop();
      if (!sc.empty()) s += "  ; → " + sc;
    }
    if (cur && viewingStopThread() && insns[i].kind == InsnKind::Call) { // 文字列を引数にとる既知関数なら中身を注釈
      std::string ca = callAnnotationAt(insns[i].address, viewStateData());
      if (!ca.empty()) s += "  ; → " + ca;
    }
    // PC が間接 call/jmp（例 callq *%rax）なら、実行前でもレジスタ状況から飛び先が判る。
    // そのアドレスを補足表示し、既知のシンボルならアドレスとシンボルの両方を出す（lldb 風）。
    if (cur && insns[i].isBranch && insns[i].indirect) {
      uint64_t tgt = 0;
      if (resolveIndirectTarget(insns[i], viewStateData(), tgt)) {
        char b[40]; snprintf(b, sizeof(b), "0x%llx", (unsigned long long)tgt);
        std::string nm = g_session.symbolName(tgt);
        s += "  ; → " + std::string(b) + (nm.empty() ? "" : ("  " + nm));
      } else {
        s += "  ; → (飛び先を解決できません)";
      }
    }
    s = layout::fitWidth(s, p.width);
    if (cur) s = "\x1b[7m" + s + "\x1b[0m";            // PC は反転
    else if (sel) s = "\x1b[4m" + s + "\x1b[0m";       // カーソル行（PC でない）は下線
    int lineRow = p.row + y++;
    g_term.putAt(p.col, lineRow, s);
    if (g_visInsns.empty()) g_visFirstAddr = insns[i].address;
    g_visLastAddr = insns[i].address;
    g_visInsns.push_back({lineRow, insns[i].address, insns[i].hasCallTarget, insns[i].callTarget});
    const Breakpoint* ub = g_session.breaks().userAt(insns[i].address);
    if (ub) {
      // 種類で色分け: SW=赤● / HW 実行=黄◆ / HW ウォッチ=シアン◆。無効は淡色の中空(○/◇)。
      const char* mark;
      if (!ub->enabled)   mark = ub->hw ? "\x1b[2m◇\x1b[0m" : "\x1b[2m○\x1b[0m";
      else if (!ub->hw)   mark = "\x1b[31m●\x1b[0m";
      else if (ub->watch) mark = "\x1b[36m◆\x1b[0m";
      else                mark = "\x1b[33m◆\x1b[0m";
      g_term.putAt(p.col, lineRow, mark);
    }
    // カーソル位置の目印（溝の 2 桁目）。PC と重なっても必ず描く（重なると ▸ が消えて見失うため）。
    if (sel) g_term.putAt(p.col + 1, lineRow, cur ? "\x1b[1;7m▸\x1b[0m" : "\x1b[1m▸\x1b[0m");
  }
  for (; y < p.height; y++) g_term.putAt(p.col, p.row + y, std::string(p.width, ' '));
}

// レジスタ領域（幅に応じて複数列）
void drawRegisters(const PaneRect& p) {
  if (!p.visible) return;
  auto regs = g_session.arch().registers(viewStateData());
  std::vector<std::string> items;
  for (auto& r : regs) {
    char b[64]; snprintf(b, sizeof(b), "%6s = 0x%016llx", r.name.c_str(), (unsigned long long)r.value);
    items.push_back(b);
  }
  int rowsAvail = std::max(1, p.height - 1);
  int colsFit = std::max(1, (p.width + layout::REGISTER_COLUMN_GAP) / (layout::REGISTER_ITEM_WIDTH + layout::REGISTER_COLUMN_GAP));
  int colsNeed = ((int)items.size() + rowsAvail - 1) / rowsAvail;
  int columns = std::min(colsFit, std::max(1, colsNeed));
  int perCol = ((int)items.size() + columns - 1) / columns;
  std::vector<std::string> lines;
  for (int y = 0; y < perCol; y++) {
    std::string line;
    for (int c = 0; c < columns; c++) {
      size_t idx = (size_t)(c * perCol + y);
      if (idx >= items.size()) break;
      line += (c ? std::string(layout::REGISTER_COLUMN_GAP, ' ') : "") + layout::fitWidth(items[idx], layout::REGISTER_ITEM_WIDTH);
    }
    lines.push_back(line);
  }
  drawPane(p, "レジスタ", lines);
}

// バックトレース領域（フレームポインタ鎖。[fp]=saved fp, [fp+8]=return。両アーキ共通）
// アドレスがいずれかのイメージの実行領域（__TEXT）内か。戻りアドレスの妥当性判定に使う。
static bool addrIsCode(uint64_t x) {
  if (!x) return false;
  for (const auto& im : g_session.images().images()) if (im.containsText(x)) return true;
  return false;
}

// x が「call/bl の直後（＝正当な戻りアドレス）」らしいか。
// x の直前に、ちょうど x で終わる call 命令が置かれているかを逆アセンブルで確かめる。
// スタック走査での誤検出（たまたまコードを指すデータ）を弾くための強い判定。
static bool addrIsCallReturn(Disassembler& dis, uint64_t x) {
  if (!addrIsCode(x)) return false;
  for (int len = 2; len <= 8; len++) {          // x86 call は 2〜7B / arm64 bl は 4B
    uint64_t s = x - (uint64_t)len;
    if (!addrIsCode(s)) continue;
    uint8_t buf[8] = {};
    if (!g_session.target().readMemory(s, buf, (size_t)len)) continue;
    auto in = dis.disasm(buf, (size_t)len, s, 1);
    if (!in.empty() && in[0].size == len && in[0].kind == InsnKind::Call) return true;
  }
  return false;
}

// from 以上のスタックを上へ走査し、最初の「戻りアドレスらしい」語を返す（見つけた語のアドレスも）。
static bool scanStackForReturn(Disassembler& dis, uint64_t from, uint64_t& outRet, uint64_t& outSlot) {
  uint64_t base = (from + 7) & ~(uint64_t)7; // 8 境界
  uint8_t buf[8192];
  size_t got = 0;
  for (size_t win = sizeof(buf); win >= 256; win /= 2) // 末尾ガードページ手前は小さく再試行
    if (g_session.target().readMemory(base, buf, win, &got)) { got = win; break; }
  if (!got) return false;
  for (size_t off = 0; off + 8 <= got; off += 8) {
    uint64_t v = 0; memcpy(&v, buf + off, 8);
    if (addrIsCallReturn(dis, v)) { outRet = v; outSlot = base + off; return true; }
  }
  return false;
}

// バックトレースを計算し、1 フレーム 1 行の配列で返す（TUI 描画・バッチ出力の共通土台）。
// color=true なら復元の注記に ANSI 淡色を付ける（TUI 用）。false なら素のテキスト（バッチ用）。
// fast=true のときは高コストなスタック走査フォールバックを使わない（CFI/fp が切れたら打ち切る）。
// 停止スレッド以外（スレッド選択で覗く別スレッド）は走査が重くなりがちなので fast で描画を軽くする。
std::vector<std::string> computeBacktrace(bool color, bool fast = false) {
  auto note = [color](const char* s) {
    return color ? (std::string("  \x1b[2m") + s + "\x1b[0m") : (std::string("  ") + s);
  };
  std::vector<std::string> lines;
  Arch& a = g_session.arch();
  const uint8_t* st = viewStateData(); // 表示中スレッド（バッチ・未選択なら停止スレッド）
  Disassembler dis(a);
  MemReader reader = [](uint64_t addr, void* buf, size_t len) {
    return g_session.target().readMemory(addr, buf, len);
  };
  Unwinder unw(g_session.images(), a, reader);

  const Image* mainExe = g_session.images().mainExecutable();
  UnwindRegs regs;
  regs.pc = a.pc(st); // 表示中スレッドの PC（停止スレッドなら stopPc と一致）
  regs.sp = a.sp(st);
  regs.fp = a.fp(st);
  regs.lr = a.linkRegister(st); // arm64 の leaf frameless 用（x86 は 0）
  uint64_t scanBase = regs.sp;  // スタック走査の開始点
  bool scanning = false;        // いちど連鎖が壊れたら以降は走査で辿る
  bool sawMain = false;
  std::string pendingNote;

  for (int depth = 0; depth < 64; depth++) {
    std::string head = fmtAddr(regs.pc, 12) + " "; // アンカー設定時は pc±0xNN、既定は 0x… 12桁
    std::string w = g_session.describe(regs.pc);
    lines.push_back(head + (w.empty() ? "" : (" " + w)) + pendingNote);
    pendingNote.clear();

    const Image* im = g_session.images().byAddress(regs.pc);
    if (im && im == mainExe) sawMain = true;
    // メインを通過して dyld（start）まで達したら実質の最外フレーム。この 1 枚を出して打ち切る
    //（その上はローダのブート領域で、辿っても残骸＝偽フレームになるだけ）。
    if (sawMain && im && im != mainExe && im->name.find("dyld") != std::string::npos) break;

    // (1) まだ自分のフレームを作っていない位置（プロローグ未実行）で止まっている場合。
    //     この時点では rbp/x29 は呼び出し元のままなので、CFI/fp の frame ルールを当てると
    //     直近の呼び出し元を飛ばす。戻り先を [sp](x86)/LR(arm64) から 1 段復元する。該当するのは:
    //       (a) IP=0 等、どのイメージにも属さない異常ジャンプ
    //       (b) 関数の最初の命令（:b foo で foo+0 停止、call した直後）
    //       (c) unwind 情報の無いコード（dylib 遅延スタブ等の `jmp *ptr` サンク。フレームを作らない）
    if (depth == 0) {
      uint32_t enc = 0; uint64_t fstart = 0;
      bool hasEnc = addrIsCode(regs.pc) && unw.encodingFor(regs.pc, enc, fstart);
      // 関数入口の判定。compact unwind は同じエンコーディングの隣接関数を 1 エントリに
      // まとめる（例: -O2 で work と main が同一 FRAME エンコーディング）ため、fstart だけでは
      // 後ろ側の関数の入口を見逃す。シンボル先頭とも照合する。
      bool atEntry = hasEnc && regs.pc == fstart;
      if (hasEnc && !atEntry) {
        if (const Image* eim = g_session.images().byAddress(regs.pc))
          if (const Symbol* s = g_session.symbols().byAddress(*eim, regs.pc))
            atEntry = (s->addr == regs.pc);
      }
      // (b') arm64 のプロローグ途中（sub sp / stp x29,x30 は済んだが add x29,sp が未実行）。
      //      x29 はまだ呼び出し元のものなので FRAME ルールだと 1 段飛ぶ。戻り先は LR に残っている。
      if (hasEnc && !atEntry && !a.retAddrAtEntryOnStack()) {
        uint64_t fn = fstart;
        if (const Image* eim = g_session.images().byAddress(regs.pc))
          if (const Symbol* s = g_session.symbols().byAddress(*eim, regs.pc)) fn = s->addr;
        if (fn < regs.pc && regs.pc - fn <= 64) {
          uint8_t buf[64] = {};
          size_t len = sizeof(buf); // プロローグは先頭 16 命令以内に収まる前提で探す
          if (g_session.target().readMemory(fn, buf, len)) {
            g_session.breaks().maskInto(fn, buf, len); // bp の BRK を元命令に戻して判定
            for (const Insn& in : dis.disasm(buf, len, fn, 16)) {
              bool setsFp = (in.mnemonic == "add" || in.mnemonic == "mov") &&
                            in.opStr.rfind("x29, sp", 0) == 0;
              if (setsFp) { atEntry = (in.address >= regs.pc); break; } // pc 以降なら未確立
            }
          }
        }
      }
      // (b'') x86 のプロローグ途中（push %rbp は済んだが mov %rsp,%rbp が未実行）。この間は rbp が
      //       まだ呼び出し元のもので、戻りアドレスは push した分だけずれた [sp+preFrameOff] にある
      //       （入口=[sp] とは位置が違う）。FRAME ルール（[rbp+8]）だと 1 段飛ぶ。フレーム確立命令
      //       mov %rsp,%rbp を探し、それが pc 以降（未実行）なら未確立と判定し、実行済みの push 分を
      //       preFrameOff に積む。frameless 関数は mov %rsp,%rbp を持たないので誤発火しない。
      uint64_t preFrameOff = 0; bool preFrame = false;
      if (hasEnc && !atEntry && a.retAddrAtEntryOnStack()) {
        uint64_t fn = fstart;
        if (const Image* eim = g_session.images().byAddress(regs.pc))
          if (const Symbol* s = g_session.symbols().byAddress(*eim, regs.pc)) fn = s->addr;
        if (fn < regs.pc && regs.pc - fn <= 64) {
          uint8_t buf[64] = {};
          size_t len = sizeof(buf);
          if (g_session.target().readMemory(fn, buf, len)) {
            g_session.breaks().maskInto(fn, buf, len);
            uint64_t pushed = 0, fpEstAddr = 0;
            for (const Insn& in : dis.disasm(buf, len, fn, 16)) {
              bool setsFp = in.mnemonic.rfind("mov", 0) == 0 &&
                            in.opStr.find("rbp") != std::string::npos &&
                            in.opStr.find("rsp") != std::string::npos;
              if (setsFp) { fpEstAddr = in.address; break; }          // フレーム確立命令
              if (in.address < regs.pc && in.mnemonic.rfind("push", 0) == 0) pushed += 8; // 実行済みの push
            }
            if (fpEstAddr && regs.pc <= fpEstAddr) { preFrame = true; preFrameOff = pushed; } // mov 未実行
          }
        }
      }
      // (d) エピローグ: PC が ret 命令上にある。pop %rbp / ldp x29,x30 が済んでいて rbp/x29 は
      //     既に呼び出し元のものになっており、戻り先は [sp](x86)／LR(arm64) にある。ここで FRAME
      //     ルール（CFI の RBP フレーム規則や fp 連鎖）を当てると「現関数の呼び出し元」を 1 段
      //     飛ばして欠落させる。ret 上なら [sp]/LR が確実な戻り先なので、入口と同じ経路で 1 段復元する。
      bool atReturn = addrIsCode(regs.pc) && kindAtPc(regs.pc) == InsnKind::Return;
      bool certain = !addrIsCode(regs.pc) || atEntry || atReturn || preFrame; // (a)(b)(b'')(d): [sp]/LR は確実に戻り先
      bool stub = addrIsCode(regs.pc) && !hasEnc;                           // (c): スタブ/サンク疑い
      if (certain || stub) {
        uint64_t spOff = preFrame ? preFrameOff : 0; // 戻りアドレスの sp からのオフセット（x86 プロローグ途中のみ非 0）
        uint64_t ret = 0;
        if (a.retAddrAtEntryOnStack()) {
          uint64_t top = 0;
          if (g_session.target().readMemory(regs.sp + spOff, &top, sizeof(top))) ret = top;
        } else ret = regs.lr;
        // (c) は確証が無いので「call/bl 直後らしさ」で誤検出を弾く。(a)(b) は addrIsCode で足りる。
        bool ok = certain ? addrIsCode(ret) : addrIsCallReturn(dis, ret);
        if (ok) {
          if (a.retAddrAtEntryOnStack()) regs.sp += spOff + 8; // 戻り先をポップした後の sp
          regs.pc = ret;                                       // fp は据え置き（＝呼び出し元フレーム）
          std::string via = a.retAddrAtEntryOnStack() ? "[sp]" : "lr";
          std::string reason;
          if (preFrame) { char o[24]; snprintf(o, sizeof(o), "[sp+0x%llx]", (unsigned long long)spOff); reason = std::string("← プロローグ途中: ") + o + " から復元"; }
          else if (atReturn) reason = "← ret 位置: " + via + " から復元";
          else reason = "← " + via + " から復元";
          pendingNote = note(reason.c_str());
          scanBase = regs.sp;
          continue;
        }
      }
    }

    // (2) 本命: CFI（compact unwind）で正確に 1 段。RBP フレームも frameless も正しく辿れる。
    if (!scanning && addrIsCode(regs.pc)) {
      UnwindRegs next;
      // sp は通常単調増加。ただし arm64 の leaf frameless（stackSize=0）は最内フレームでのみ
      // sp 不変のまま LR へ戻るのが正しい（next.lr=0 なので 2 段目以降で再発せずループしない）。
      bool stepped = unw.step(regs, next);
      bool spOk = next.sp > regs.sp || (depth == 0 && next.sp == regs.sp && next.pc != regs.pc);
      if (stepped && next.pc && addrIsCode(next.pc) && spOk) {
        scanBase = regs.fp ? regs.fp + 16 : next.sp;
        regs = next;
        continue;
      }
    }

    // (3) フォールバック: __unwind_info が無い/DWARF 等。フレームポインタ(rbp/x29)連鎖で次段。
    if (!scanning && regs.fp) {
      uint64_t slot[2] = {};
      if (g_session.target().readMemory(regs.fp, slot, sizeof(slot)) &&
          slot[0] > regs.fp && addrIsCode(slot[1])) {
        scanBase = regs.fp + 16;
        regs.sp = regs.fp + 16; regs.pc = slot[1]; regs.fp = slot[0];
        pendingNote = note("← fp 連鎖");
        continue;
      }
    }

    // (4) 特別対応: 連鎖が切れた／呼び出し元が不正。スタック走査で戻りアドレスを復元（推定）。
    //     常に sp から上へ（fp は壊れている可能性があるので当てにしない）。
    if (fast) break; // 別スレッド表示時は高コストな走査を避け、ここで打ち切る
    uint64_t ret = 0, slotAt = 0;
    uint64_t from = scanning ? scanBase : regs.sp;
    if (scanStackForReturn(dis, from, ret, slotAt)) {
      regs.pc = ret; regs.fp = 0; regs.sp = slotAt + 8;
      scanning = true; scanBase = slotAt + 8;
      pendingNote = note("← スタック走査で復元(推定)");
      continue;
    }
    break; // これ以上は辿れない
  }
  return lines;
}

void drawBacktrace(const PaneRect& p) {
  if (!p.visible) return;
  // 停止スレッドは従来どおり完全なバックトレース。別スレッドを覗くときは走査を省いて軽量に。
  drawPane(p, "バックトレース", computeBacktrace(true, !viewingStopThread()));
}

// スレッド領域（★=停止スレッド / 👁=表示中。Tab でフォーカスすると ↑↓ で選択＝表示切替）
void drawThreads(const PaneRect& p) {
  if (!p.visible) return;
  std::vector<std::string> lines;
  auto ths = g_session.target().threads();
  std::sort(ths.begin(), ths.end()); // selectThread と同じ安定順
  thread_act_t stopT = g_session.stopThread();
  thread_act_t viewT = g_viewThread ? g_viewThread : stopT;
  bool focus = (g_focus == Focus::Threads);
  for (thread_act_t t : ths) {
    const char* m = (t == stopT) ? "★" : "  ";
    char b[48]; snprintf(b, sizeof(b), "%s%s 0x%x", m, (t == viewT ? "👁" : "  "), t);
    std::string s(b);
    if (focus && t == viewT) s = "\x1b[7m" + s + "\x1b[0m"; // 表示中スレッドの行を反転（tid 基準）
    lines.push_back(s);
  }
  drawPane(p, std::string(focus ? "▶" : "") + "スレッド " + std::to_string(ths.size()), lines);
}

// ----- プロセス選択 -----
// ---- 名前ベースの予約ブレイク（未ロードのライブラリのシンボルを指定されたとき）----
// ユーザが対話で b/bh/w に、まだロードされていないライブラリのシンボル（例 libfoo!bar や、
// どのイメージにもまだ無い bar）を渡したとき、失敗で終えずに「予約」しておき、dlopen でそのシンボルが
// 解決できるようになった停止で改めて張る（lldb の pending breakpoint 相当）。保存ブレイク
// （UUID+unslid でロード後に復元）とは別経路で、こちらは式（名前）を保持し、再評価で解決する。
struct PendingNameBp {
  int pid = 0;        // 表示・削除用の予約番号（P1, P2…）
  std::string expr;   // ユーザが打った式（例 "libfoo!bar" / "bar"）。再評価に使う
  int kind = 0;       // 0=ソフト / 1=HW 実行 / 2=ウォッチ
  int watchSize = 8;  // kind==2
  bool onR = false, onW = false; // kind==2
  bool oneshot = false; // 一度きり（tb/tbh）
};
std::vector<PendingNameBp> g_pendingName;
int g_pendingNameSeq = 0;
size_t g_pendingImgCount = 0; // 直近に解決を試みたときのイメージ数（増えた時だけ再評価＝全走査の無駄打ち回避）

void doAttach(pid_t pid) {
  std::string err;
  if (g_session.attach(pid, err)) {
    g_state = UiState::Running;
    g_message = "attached pid " + std::to_string(pid);
    g_pendingName.clear(); g_pendingImgCount = 0; g_autocmdSeen.clear(); // 新しいセッション: 前の対象の予約は持ち越さない
  } else {
    g_message = "attach 失敗: " + err;
  }
}

void render(); // 定義は後方。doRestart/saveBreakpoints から使うので前方宣言。

// 直近に :run/launch で起動した対象の引数（再起動用）。:attach で付けた対象では空のまま。
std::vector<std::string> g_launchArgs;
// launch 直後はまだ dyld 前（images 未ロード・Running）なので、保存ブレイクの復元は
// エントリ停止（onStoppedEvent）まで遅延する。true のとき次の確定停止で一度だけ復元する。
bool g_restorePending = false;

// Image の UUID を大文字 32 桁で返す（ブレイク永続化のキー）。無ければ空。
static std::string uuidHexOf(const Image& img) {
  if (!img.hasUuid) return "";
  char hex[33];
  for (int i = 0; i < 16; i++) snprintf(hex + i * 2, 3, "%02X", img.uuid[i]);
  return std::string(hex, 32);
}

// まだ所属イメージが未ロードで張れていない保存ブレイク（dlopen 待ち）。停止のたびに再挑戦する。
std::vector<BpRecord> g_pendingBp;

// 1 件の保存レコードを、所属イメージがロード済みなら張る。張れたら true。未ロードなら false。
static bool applyOneBp(const BpRecord& r, bool& usedHw) {
  const Image* im = nullptr;
  for (const auto& x : g_session.images().images()) if (uuidHexOf(x) == r.imageUuid) { im = &x; break; }
  if (!im) return false; // そのイメージがまだ無い（dlopen 前）
  uint64_t addr = r.unslid + im->slide;
  const Breakpoint* nb;
  if (r.kind == 2)      { nb = g_session.breaks().addWatch(addr, r.watchSize ? r.watchSize : 8, r.onRead, r.onWrite); usedHw = true; }
  else if (r.kind == 1) { nb = g_session.breaks().addHw(addr); usedHw = true; }
  else                  { nb = g_session.breaks().add(addr); }
  if (nb && !r.enabled) g_session.breaks().setEnabled(nb->id, false);
  return nb != nullptr;
}

// 保留中（dlopen 待ち）の保存ブレイクのうち、イメージがロード済みになったものを張る。返り値=今回張れた件数。
// onStoppedEvent から毎停止で呼ぶ。dlopen 後に（別のブレイク等で）停止した時点で自動的に張られる。
int applyPendingBreakpoints() {
  if (g_pendingBp.empty()) return 0;
  int applied = 0; bool anyHw = false;
  std::vector<BpRecord> still;
  for (const auto& r : g_pendingBp) {
    if (applyOneBp(r, anyHw)) applied++;
    else still.push_back(r); // まだ未ロード → 次の停止で再挑戦
  }
  g_pendingBp.swap(still);
  if (anyHw) g_session.syncHwBreaks();
  return applied;
}

// 永続化されたブレイクを読み、現在ロード済みイメージへ同一アドレスで張り直す。返り値=復元件数（ファイル無し=-1）。
// 主実行ファイルの UUID をキーにファイルを引き、各行は所属イメージ UUID＋unslid なので ASLR/再実行に強い。
// エントリ時点で未ロードのイメージ（dlopen で後から読む分）は g_pendingBp へ回し、以降の停止で張り直す。
int restoreBreakpoints() {
  g_pendingBp.clear();
  g_pendingName.clear(); g_pendingImgCount = 0; g_autocmdSeen.clear(); // fresh :run: 前セッションの予約は持ち越さない
  g_session.refreshImages();
  const Image* mainImg = g_session.images().mainExecutable();
  if (!mainImg) return -1;
  std::string mainUuid = uuidHexOf(*mainImg);
  if (mainUuid.empty()) return -1;
  std::vector<BpRecord> recs;
  if (!BreakpointStore::load(mainUuid, recs)) return -1; // ファイルが無い＝何もしない
  int applied = 0; bool anyHw = false;
  for (const auto& r : recs) {
    if (applyOneBp(r, anyHw)) applied++;
    else g_pendingBp.push_back(r); // 未ロードのイメージ（dlopen 待ち）は保留
  }
  if (anyHw) g_session.syncHwBreaks();
  return applied;
}

// w キー: 今のユーザブレイクを永続化する（明示操作でのみ保存。無操作の終了では触らない＝勝手に消さない）。
// 各ブレイクを所属イメージ UUID＋unslid にして主実行ファイル UUID のファイルへ保存。ファイルはユーザ所有へ戻す。
void saveBreakpoints() {
  if (!g_session.isAttached()) {
    g_message = "ブレイク保存は実行中（attach 中）のみ。対象が生きているうちに w を押してください"; render(); return;
  }
  g_session.refreshImages();
  const Image* mainImg = g_session.images().mainExecutable();
  if (!mainImg) { g_message = "主実行ファイルが見つからず保存できません"; render(); return; }
  std::string mainUuid = uuidHexOf(*mainImg);
  if (mainUuid.empty()) { g_message = "主実行ファイルに UUID が無く保存できません"; render(); return; }
  std::vector<BpRecord> recs; int skipped = 0;
  for (const auto& b : g_session.breaks().list()) {
    if (b.oneshot) continue; // 一度きりは永続化しない
    const Image* im = g_session.images().byAddress(b.addr);
    std::string u = im ? uuidHexOf(*im) : "";
    if (u.empty()) { skipped++; continue; } // イメージ外（JIT/ヒープ等）は復元不能なので保存しない
    BpRecord r;
    r.imageUuid = u; r.unslid = b.addr - im->slide;
    r.kind = b.watch ? 2 : (b.hw ? 1 : 0);
    r.enabled = b.enabled; r.watchSize = b.watchSize; r.onRead = b.onRead; r.onWrite = b.onWrite;
    recs.push_back(std::move(r));
  }
  std::string err;
  if (!BreakpointStore::save(mainUuid, recs, err)) { g_message = "保存失敗: " + err; render(); return; }
  std::string msg = "ブレイク " + std::to_string(recs.size()) + " 件を保存";
  if (skipped) msg += "（イメージ外 " + std::to_string(skipped) + " 件は除外）";
  msg += " → " + BreakpointStore::pathForUuid(mainUuid) + "  （次回 :run 時に自動復元）";
  g_message = msg;
  render();
}

// バイナリを起動してデバッグ開始。args[0]=実行ファイルパス、以降は対象への引数。
// restoreSaved=true なら、永続化済みブレイク（w キーで保存した分）をエントリ停止後に自動で張り直す。
// :restart は自前でブレイクを引き継ぐので false で呼ぶ（二重復元を避ける）。
void doLaunch(const std::vector<std::string>& args, bool restoreSaved = true) {
  if (args.empty() || args[0].empty()) { g_message = "起動するファイルパスを指定してください"; return; }
  std::vector<char*> cargv;
  for (const auto& s : args) cargv.push_back(const_cast<char*>(s.c_str()));
  cargv.push_back(nullptr);
  std::string err;
  g_pendingImgCount = 0; // 新プロセスのイメージロードで予約を再評価できるように
  if (g_session.launch(args[0], cargv.data(), err)) {
    g_launchArgs = args; // 再起動（:restart）で同じ引数・同じアドレスで起動し直せるよう控える
    g_state = g_session.stopped() ? UiState::Stopped : UiState::Running; // エントリへ走行中→Running、停止済み→Stopped
    g_message = "起動: " + args[0] + "  （エントリで停止します。出力は " + args[0] + ".ta2debug.log）";
    // 保存ブレイクの復元は dyld 完了後（エントリ停止）に行う。ここでは予約だけ（TUI のみ）。
    g_restorePending = (restoreSaved && g_interactive);
  } else {
    g_message = "起動失敗: " + err;
  }
}

// 対象を終了させて、同じ引数・同じアドレス（ASLR 無効で slide=0）で起動し直す。
// ユーザが張ったブレイクは控えておき、再起動後に同一アドレスへ張り直す（種別・有効状態も保つ）。
// 注釈（.t2a）は UUID 別ファイルに永続化されているので自動で復活する。
void doRestart() {
  if (g_launchArgs.empty()) {
    g_message = ":run で起動した対象のみ再起動できます（:attach で付けた対象は不可）"; render(); return;
  }
  // 再起動後に張り直すユーザブレイクを控える（list はコピーを返す）。
  std::vector<Breakpoint> saved = g_session.breaks().list();
  pid_t oldpid = g_session.isAttached() ? g_session.pid() : 0;
  if (g_session.isAttached()) g_session.detach(); // 自分で起動した子は Target::detach が SIGKILL する
  g_session.breaks().removeAll();                 // 旧 task 向けのユーザ一覧を一掃（新プロセスへ張り直すため）
  g_pendingBp.clear();                            // 保留中の dlopen 待ちブレイクも破棄（再起動は自前で引き継ぐ）
  if (oldpid > 0) { int st; while (waitpid(oldpid, &st, 0) < 0 && errno == EINTR) {} } // 旧プロセスを回収（ゾンビ防止）
  g_state = UiState::Idle;

  auto args = g_launchArgs; // doLaunch が g_launchArgs を書き換えるので退避
  doLaunch(args, /*restoreSaved=*/false); // 控えたブレイクを自分で張り直すのでファイル復元はしない
  if (g_state == UiState::Idle) { render(); return; } // 起動失敗（doLaunch がメッセージ済み）

  // ブレイクを同一アドレスへ張り直す（種別と有効状態を保つ）。
  int reapplied = 0; bool anyHw = false;
  for (const auto& b : saved) {
    if (b.oneshot) continue; // 一度きりは再起動で引き継がない（使い捨て）
    const Breakpoint* nb;
    if (b.hw && b.watch) { nb = g_session.breaks().addWatch(b.addr, b.watchSize, b.onRead, b.onWrite); anyHw = true; }
    else if (b.hw)       { nb = g_session.breaks().addHw(b.addr); anyHw = true; }
    else                 { nb = g_session.breaks().add(b.addr); }
    if (nb) { if (!b.enabled) g_session.breaks().setEnabled(nb->id, false); reapplied++; }
  }
  if (anyHw) g_session.syncHwBreaks();

  g_curAddr = 0; g_disasmFollow = true; g_disasmTop = 0; g_disasmTrail.clear(); g_viewThread = 0;
  char m[200];
  if (saved.empty()) snprintf(m, sizeof(m), "再起動: %s（エントリで停止）", args[0].c_str());
  else snprintf(m, sizeof(m), "再起動: %s（エントリで停止。ブレイク %d/%zu 件を復元）",
                args[0].c_str(), reapplied, saved.size());
  g_message = m;
  render();
}

void openPicker() {
  g_procs = listProcesses();
  g_pickFilter.clear();
  g_pickSel = 0;
  g_pickTop = 0;
  g_escState = 0;
  g_pickerMode = true;
}

void closePicker() {
  g_pickerMode = false;
  g_pickFilter.clear();
  g_escState = 0;
}

// 現在のフィルタに一致するプロセス。フィルタを空白区切りのトークンに分け、
// 「名前 パス 引数 pid」をつないだ文字列に全トークンが含まれる行だけ残す（大小無視・順不同）。
std::vector<const ProcessInfo*> pickerFiltered() {
  std::vector<const ProcessInfo*> r;

  std::vector<std::string> toks;
  {
    std::string cur;
    for (char c : g_pickFilter) {
      if (c == ' ' || c == '\t') { if (!cur.empty()) { toks.push_back(cur); cur.clear(); } }
      else cur += (char)std::tolower((unsigned char)c);
    }
    if (!cur.empty()) toks.push_back(cur);
  }

  for (const auto& p : g_procs) {
    std::string hay = p.name + " " + p.path + " " + p.args + " " + std::to_string(p.pid);
    std::transform(hay.begin(), hay.end(), hay.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    bool all = true;
    for (const auto& t : toks) if (hay.find(t) == std::string::npos) { all = false; break; }
    if (all) r.push_back(&p);
  }
  return r;
}

// 1 行ぶんの固定プレフィックス（マーカ＋pid）と、横スクロール対象の本体（名前＋引数）。
std::string pickerPrefix(const ProcessInfo* p) {
  char b[32]; snprintf(b, sizeof(b), " %s %6d  ", p->attachable ? "✓" : "×", p->pid);
  return std::string(b);
}
std::string pickerBody(const ProcessInfo* p) {
  std::string disp = !p->name.empty() ? p->name : (!p->path.empty() ? p->path : std::string("(不明)"));
  if (!p->args.empty()) disp += "  " + p->args;
  return disp;
}

void pickerMove(int delta) {
  auto f = pickerFiltered();
  g_pickHScroll = 0; // 選択が動いたら横位置は先頭へ
  if (f.empty()) { g_pickSel = 0; return; }
  g_pickSel += delta;
  if (g_pickSel < 0) g_pickSel = 0;
  if (g_pickSel >= (int)f.size()) g_pickSel = (int)f.size() - 1;
}

// 選択行の横スクロール（dir=+1 右 / -1 左）。本体がウィンドウに収まる行では何もしない。
void pickerScrollH(int dir) {
  int step = std::max(1, g_term.cols() / 2); // 画面幅の半分ずつ送る
  g_pickHScroll += dir * step;
  if (g_pickHScroll < 0) g_pickHScroll = 0;
  auto f = pickerFiltered();
  if (g_pickSel >= 0 && g_pickSel < (int)f.size()) {
    const ProcessInfo* p = f[g_pickSel];
    int bodyW = layout::displayWidth(pickerBody(p));
    int visBody = std::max(1, g_term.cols() - layout::displayWidth(pickerPrefix(p)));
    int maxScroll = std::max(0, bodyW - visBody); // これ以上送っても末尾が見えるだけ
    if (g_pickHScroll > maxScroll) g_pickHScroll = maxScroll;
  } else {
    g_pickHScroll = 0;
  }
}

// ページ送り（dir=+1 次ページ / -1 前ページ）。選択とスクロールを 1 画面分まとめて動かす。
void pickerPage(int dir) {
  auto f = pickerFiltered();
  int n = (int)f.size();
  g_pickHScroll = 0; // 選択が動いたら横位置は先頭へ
  if (n == 0) { g_pickSel = 0; g_pickTop = 0; return; }
  int rows = std::max(1, g_term.rows() - 3); // ヘッダ + フィルタ + フッタ
  g_pickSel += dir * rows;
  if (g_pickSel < 0) g_pickSel = 0;
  if (g_pickSel >= n) g_pickSel = n - 1;
  int maxTop = std::max(0, n - rows);
  g_pickTop += dir * rows;
  if (g_pickTop < 0) g_pickTop = 0;
  if (g_pickTop > maxTop) g_pickTop = maxTop;
}

void drawPicker(int rows, int cols) {
  auto f = pickerFiltered();
  int okCount = 0;
  for (auto* p : f) if (p->attachable) okCount++;

  char hdr[160];
  snprintf(hdr, sizeof(hdr), " ta2debug  プロセス選択  表示 %d/%d 件  アタッチ可 %d 件 ",
           (int)f.size(), (int)g_procs.size(), okCount);
  g_term.putAt(0, 0, std::string("\x1b[7m") + layout::fitWidth(hdr, cols) + "\x1b[0m");
  g_term.putAt(0, 1, layout::fitWidth("フィルタ: " + g_pickFilter + "\x1b[7m \x1b[0m"
                                      + "   \x1b[2m（×印=アタッチ不可）\x1b[0m", cols));

  int listTop = 2;
  int listRows = std::max(1, rows - 3); // ヘッダ + フィルタ + フッタ

  if (g_pickSel >= (int)f.size()) g_pickSel = (int)f.size() - 1;
  if (g_pickSel < 0) g_pickSel = 0;
  if (g_pickSel < g_pickTop) g_pickTop = g_pickSel;
  if (g_pickSel >= g_pickTop + listRows) g_pickTop = g_pickSel - listRows + 1;
  if (g_pickTop < 0) g_pickTop = 0;

  for (int y = 0; y < listRows; y++) {
    int idx = g_pickTop + y;
    if (idx < (int)f.size()) {
      const ProcessInfo* p = f[idx];
      bool ok = p->attachable;
      bool sel = (idx == g_pickSel);
      std::string prefix = pickerPrefix(p);
      std::string body = pickerBody(p); // 名前＋引数（横スクロール対象）
      // 選択行だけ横スクロール。プレフィックス（マーカ＋pid）は固定。
      if (sel && g_pickHScroll > 0) body = layout::dropLeft(body, g_pickHScroll);
      std::string text = layout::fitWidth(prefix + body, cols);
      // 選択行は反転。アタッチ不可の行は淡色（選択時は反転＋淡色）。
      std::string on;
      if (sel && !ok) on = "\x1b[7;2m";
      else if (sel) on = "\x1b[7m";
      else if (!ok) on = "\x1b[2m";
      if (!on.empty()) text = on + text + "\x1b[0m";
      g_term.putAt(0, listTop + y, text);
    } else {
      g_term.putAt(0, listTop + y, std::string(cols, ' '));
    }
  }

  g_term.putAt(0, rows - 1,
               layout::fitWidth("↑↓/C-p,C-n 行   C-f/C-b ページ   ←→ 引数スクロール   Enter アタッチ   文字でフィルタ   ESC 取消", cols));
}

// ===== ブレイクポイント編集オーバレイ =====
void openBpEditor() {
  g_bpSel = 0; g_bpTop = 0; g_bpEsc = 0; g_bpInput = false; g_bpInputBuf.clear(); g_bpEditMsg.clear();
  g_bpEditMode = true;
}
void closeBpEditor() { g_bpEditMode = false; g_bpInput = false; g_bpInputBuf.clear(); g_bpEditMsg.clear(); g_message.clear(); }

// 種別の短い名前。
static const char* bpKindName(const Breakpoint& b) {
  if (b.watch) return "HW watch";
  if (b.hw)    return "HW exec ";
  return "SW      ";
}
// watch のアクセス表記。
static const char* bpRw(const Breakpoint& b) { return (b.onRead && b.onWrite) ? "rw" : b.onRead ? "r " : b.onWrite ? "w " : "- "; }

// 選択中のブレイク（無ければ nullptr）。list() はコピーを返すので添字で引く。
static Breakpoint bpSelectedCopy(bool& ok) {
  const auto& v = g_session.breaks().list();
  if (g_bpSel < 0 || g_bpSel >= (int)v.size()) { ok = false; return Breakpoint{}; }
  ok = true; return v[g_bpSel];
}

// 指定アドレスに、種別・有効状態・ウォッチ条件でブレイクを張り直す（旧 id は削除済み前提）。
// 失敗（HW スロット不足など）で nullptr。成功で新しい Breakpoint*。
static const Breakpoint* bpAddKind(int kind, uint64_t addr, bool enabled, int wsize, bool onR, bool onW) {
  const Breakpoint* nb;
  if (kind == 2)      nb = g_session.breaks().addWatch(addr, wsize ? wsize : 8, onR, onW);
  else if (kind == 1) nb = g_session.breaks().addHw(addr);
  else                nb = g_session.breaks().add(addr);
  if (nb) { if (!enabled) g_session.breaks().setEnabled(nb->id, enabled); g_session.syncHwBreaks(); }
  return nb;
}

// old を消して newKind/newAddr/… で張り直す。失敗したら元に戻す（best-effort）。成功で true。
// kind: 0=SW,1=HW exec,2=HW watch。
static bool bpRebuild(const Breakpoint& old, int newKind, uint64_t newAddr, int wsize, bool onR, bool onW) {
  bool en = old.enabled;
  int oldKind = old.watch ? 2 : old.hw ? 1 : 0;
  g_session.breaks().removeId(old.id);
  if (bpAddKind(newKind, newAddr, en, wsize, onR, onW)) {
    g_bpSel = (int)g_session.breaks().list().size() - 1; // 張り直しで末尾に付くので選択を追従させる
    return true;
  }
  // ロールバック: 元の種別・アドレスで戻す
  bpAddKind(oldKind, old.addr, en, old.watchSize, old.onRead, old.onWrite);
  g_bpSel = (int)g_session.breaks().list().size() - 1;
  return false;
}

void drawBpEditor(int rows, int cols) {
  const auto& v = g_session.breaks().list();
  int n = (int)v.size();
  if (g_bpSel >= n) g_bpSel = n - 1;
  if (g_bpSel < 0) g_bpSel = 0;

  char hdr[160];
  snprintf(hdr, sizeof(hdr), " ta2debug  ブレイクポイント編集  %d 件 ", n);
  g_term.putAt(0, 0, std::string("\x1b[7m") + layout::fitWidth(hdr, cols) + "\x1b[0m");
  g_term.putAt(0, 1, layout::fitWidth(
      "\x1b[2md 削除  e/Space 有効無効  h Soft⇄Hard  a アドレス  s サイズ(watch)  r アクセス(watch)  ESC/q 閉じる\x1b[0m", cols));

  int listTop = 2;
  int listRows = std::max(1, rows - 3);
  if (g_bpSel < g_bpTop) g_bpTop = g_bpSel;
  if (g_bpSel >= g_bpTop + listRows) g_bpTop = g_bpSel - listRows + 1;
  if (g_bpTop < 0) g_bpTop = 0;

  for (int y = 0; y < listRows; y++) {
    int idx = g_bpTop + y;
    if (idx < n) {
      const Breakpoint& b = v[idx];
      bool sel = (idx == g_bpSel);
      std::string where = g_session.describe(b.addr);
      char line[320];
      if (b.watch)
        snprintf(line, sizeof(line), " #%-3d [%s] %s 0x%010llx  %dB %s  %lluhit  %s",
                 b.id, b.enabled ? "有効" : "無効", bpKindName(b),
                 (unsigned long long)b.addr, b.watchSize, bpRw(b),
                 (unsigned long long)b.hits, where.c_str());
      else
        snprintf(line, sizeof(line), " #%-3d [%s] %s 0x%010llx  %lluhit  %s",
                 b.id, b.enabled ? "有効" : "無効", bpKindName(b),
                 (unsigned long long)b.addr, (unsigned long long)b.hits, where.c_str());
      std::string text = layout::fitWidth(line, cols);
      std::string on;
      if (sel && !b.enabled) on = "\x1b[7;2m";
      else if (sel)          on = "\x1b[7m";
      else if (!b.enabled)   on = "\x1b[2m";
      if (!on.empty()) text = on + text + "\x1b[0m";
      g_term.putAt(0, listTop + y, text);
    } else {
      g_term.putAt(0, listTop + y, std::string(cols, ' '));
    }
  }
  if (n == 0) g_term.putAt(0, listTop, layout::fitWidth("  （ブレイクポイントなし。:b <式> などで設定してから）", cols));

  std::string foot;
  if (g_bpInput) foot = "新しいアドレス(16進): " + g_bpInputBuf + "\x1b[7m \x1b[0m   Enter 確定  ESC 取消";
  else if (!g_bpEditMsg.empty()) foot = g_bpEditMsg;
  else foot = "↑↓ 選択   d/e/h/a/s/r 編集   ESC/q 閉じる";
  g_term.putAt(0, rows - 1, layout::fitWidth(foot, cols));
}

// アドレス入力確定: 選択ブレイクを同種別で新アドレスへ張り直す。
void bpApplyNewAddr() {
  bool ok; Breakpoint sel = bpSelectedCopy(ok);
  if (!ok) { g_bpInput = false; return; }
  if (g_bpInputBuf.empty()) { g_bpInput = false; g_bpInputBuf.clear(); return; }
  uint64_t addr = parseNum(g_bpInputBuf.rfind("0x", 0) == 0 || g_bpInputBuf.rfind("0X", 0) == 0
                               ? g_bpInputBuf : ("0x" + g_bpInputBuf));
  g_bpInput = false; g_bpInputBuf.clear();
  if (!addr) { g_bpEditMsg = "アドレスが不正です"; return; }
  int kind = sel.watch ? 2 : sel.hw ? 1 : 0;
  if (bpRebuild(sel, kind, addr, sel.watchSize, sel.onRead, sel.onWrite)) {
    char m[64]; snprintf(m, sizeof(m), "#%d を 0x%llx へ移動", sel.id, (unsigned long long)addr); g_bpEditMsg = m;
  } else g_bpEditMsg = "変更に失敗（HW スロット不足など。元に戻しました）";
}

// 編集アクション（選択ブレイクに対して）。
void bpActDelete() {
  bool ok; Breakpoint sel = bpSelectedCopy(ok); if (!ok) return;
  bool hw = sel.hw;
  if (g_session.breaks().removeId(sel.id)) { if (hw) g_session.syncHwBreaks();
    char m[32]; snprintf(m, sizeof(m), "#%d を削除", sel.id); g_bpEditMsg = m; }
  else g_bpEditMsg = "削除に失敗";
}
void bpActToggleEnabled() {
  bool ok; Breakpoint sel = bpSelectedCopy(ok); if (!ok) return;
  bool want = !sel.enabled;
  if (g_session.breaks().setEnabled(sel.id, want)) { g_session.syncHwBreaks();
    char m[32]; snprintf(m, sizeof(m), "#%d を%s", sel.id, want ? "有効化" : "無効化"); g_bpEditMsg = m; }
  else g_bpEditMsg = "切替に失敗";
}
void bpActToggleSoftHard() {
  bool ok; Breakpoint sel = bpSelectedCopy(ok); if (!ok) return;
  if (sel.watch) { g_bpEditMsg = "ウォッチは Soft/Hard 切替の対象外（a/s/r で条件編集）"; return; }
  int newKind = sel.hw ? 0 : 1; // HW exec ⇄ SW
  if (bpRebuild(sel, newKind, sel.addr, 0, false, false)) {
    char m[48]; snprintf(m, sizeof(m), "#%d を %s へ", sel.id, newKind ? "HW 実行ブレイク" : "ソフトブレイク"); g_bpEditMsg = m; }
  else g_bpEditMsg = "切替に失敗（HW スロット不足など。元に戻しました）";
}
void bpActCycleWatchSize() {
  bool ok; Breakpoint sel = bpSelectedCopy(ok); if (!ok) return;
  if (!sel.watch) { g_bpEditMsg = "サイズ変更はウォッチのみ"; return; }
  int sizes[4] = {1,2,4,8}; int cur = 0; for (int i=0;i<4;i++) if (sel.watchSize==sizes[i]) cur=i;
  int ns = sizes[(cur+1)%4];
  if (bpRebuild(sel, 2, sel.addr, ns, sel.onRead, sel.onWrite)) {
    char m[48]; snprintf(m, sizeof(m), "#%d の監視サイズを %dB へ", sel.id, ns); g_bpEditMsg = m; }
  else g_bpEditMsg = "変更に失敗（元に戻しました）";
}
void bpActCycleWatchAccess() {
  bool ok; Breakpoint sel = bpSelectedCopy(ok); if (!ok) return;
  if (!sel.watch) { g_bpEditMsg = "アクセス変更はウォッチのみ"; return; }
  // r → w → rw → r ...
  bool nR, nW;
  if (sel.onRead && !sel.onWrite)      { nR=false; nW=true; }
  else if (!sel.onRead && sel.onWrite) { nR=true;  nW=true; }
  else                                 { nR=true;  nW=false; }
  if (bpRebuild(sel, 2, sel.addr, sel.watchSize, nR, nW)) {
    char m[48]; snprintf(m, sizeof(m), "#%d の監視を %s へ", sel.id, (nR&&nW)?"rw":nR?"r":"w"); g_bpEditMsg = m; }
  else g_bpEditMsg = "変更に失敗（元に戻しました）";
}

void bpEditorMove(int d) {
  int n = (int)g_session.breaks().list().size();
  if (n == 0) { g_bpSel = 0; return; }
  g_bpSel += d; if (g_bpSel < 0) g_bpSel = 0; if (g_bpSel >= n) g_bpSel = n - 1;
}

void handleBpEditorKey(int c) {
  if (g_bpInput) { // アドレス入力中
    if (c == 27) { g_bpInput = false; g_bpInputBuf.clear(); render(); return; }
    if (c == '\r' || c == '\n') { bpApplyNewAddr(); render(); return; }
    if (c == 127 || c == 8) { if (!g_bpInputBuf.empty()) g_bpInputBuf.pop_back(); render(); return; }
    if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') || c == 'x' || c == 'X')
      g_bpInputBuf.push_back((char)c);
    render(); return;
  }
  if (c == 27) { closeBpEditor(); render(); return; }   // ESC 即閉じる
  if (c == KEY_UP)   { bpEditorMove(-1); render(); return; }
  if (c == KEY_DOWN) { bpEditorMove(+1); render(); return; }
  if (c == 'q') { closeBpEditor(); render(); return; }
  if (c == 16) { bpEditorMove(-1); render(); return; } // Ctrl-P
  if (c == 14) { bpEditorMove(+1); render(); return; } // Ctrl-N
  // 以降はブレイクを触る操作（停止中・attach 中のみ）。
  bool canEdit = (g_state == UiState::Stopped && g_session.isAttached());
  if (!canEdit) { g_bpEditMsg = "編集は停止中（attach 中）のみ"; render(); return; }
  g_bpEditMsg.clear();
  switch (c) {
    case 'd': case 'x': bpActDelete(); break;
    case 'e': case ' ': bpActToggleEnabled(); break;
    case 'h':           bpActToggleSoftHard(); break;
    case 's':           bpActCycleWatchSize(); break;
    case 'r':           bpActCycleWatchAccess(); break;
    case 'a': {         bool ok; bpSelectedCopy(ok); if (ok) { g_bpInput = true; g_bpInputBuf.clear(); } break; }
    default: break;
  }
  int n = (int)g_session.breaks().list().size();
  if (g_bpSel >= n) g_bpSel = std::max(0, n - 1);
  render();
}

// コマンド入力中はハードウェアカーソルを入力位置（最下行の ":"+入力文字列の末尾）に出し、
// それ以外は隠す。各 flush の直前（選択オーバレイ描画の後）に呼ぶこと。
static void updateInputCursor(int cols, int rows) {
  if (g_cmdMode) {
    // カーソルは末尾ではなく挿入位置（g_cmdCursor）に出す。":" + カーソル手前までの表示幅が桁。
    if (g_cmdCursor < 0) g_cmdCursor = 0;
    if (g_cmdCursor > (int)g_cmdline.size()) g_cmdCursor = (int)g_cmdline.size();
    int col = layout::displayWidth(":" + g_cmdline.substr(0, (size_t)g_cmdCursor)); // ANSI=0 / 全角=2 を考慮
    if (col > cols - 1) col = cols - 1;
    if (col < 0) col = 0;
    g_term.showCursorAt(col, rows - 1);
  } else {
    g_term.hideCursor();
  }
}

// ----- 描画 -----
void render() {
  g_term.querySize();
  int rows = g_term.rows(), cols = g_term.cols();
  // 画面の「かたち」が前回と同じなら全消去（\x1b[2J）せず原点復帰だけにして上書き描画する。
  // 各ペインは矩形の全行を全幅で埋める作りなので残渣は出ず、全消去の一瞬のブランク（＝チラつき）
  // を避けられる。かたちが変わる時（状態/レイアウト/オーバレイ/サイズ切替）だけ一度だけ全消去する。
  {
    static std::string prevShape;
    char sh[128];
    snprintf(sh, sizeof(sh), "%d/%d/%d%d/%d/%d%d%d/%dx%d",
             (int)g_state, g_layout, g_pickerMode ? 1 : 0, g_bpEditMode ? 1 : 0, g_output.empty() ? 0 : 1,
             g_showReg, g_showBt, g_showTh, cols, rows);
    if (prevShape != sh) { g_term.clear(); prevShape = sh; }
    else g_term.home();
  }

  if (g_pickerMode) {
    drawPicker(rows, cols);
    g_term.drawSelectionOverlay();
    g_term.flush();
    return;
  }

  if (g_bpEditMode) {
    drawBpEditor(rows, cols);
    g_term.drawSelectionOverlay();
    g_term.flush();
    return;
  }

  // ヘッダ
  char hdr[256];
  const char* st = g_state == UiState::Idle ? "No attached"
                 : g_state == UiState::Running ? "running" : "stopped";
  if (g_session.isAttached())
    snprintf(hdr, sizeof(hdr), "ta2debug  pid:%d  [%s]", g_session.pid(), st);
  else
    snprintf(hdr, sizeof(hdr), "ta2debug  [%s]", st);
  std::string hline = std::string("\x1b[7m ") + hdr;
  if (g_state == UiState::Stopped) {
    std::string where = g_session.describe(g_session.stopPc());
    if (!where.empty()) hline += "  @ " + where;
    const Breakpoint* ub = g_session.breaks().userAt(g_session.stopPc());
    if (ub) { char bm[56]; snprintf(bm, sizeof(bm), "  %s#%d(%lluhit)", ub->hw ? "◆" : "●", ub->id, (unsigned long long)ub->hits); hline += bm; }
    int wid = g_session.lastWatchHit(); // ウォッチ命中（PC は命令側なので別途表示）
    if (wid >= 0) { const Breakpoint* wb = g_session.breaks().byId(wid);
      if (wb) { char bm[96]; snprintf(bm, sizeof(bm), "  ◆W#%d(%lluhit) @0x%llx", wid, (unsigned long long)wb->hits, (unsigned long long)wb->addr); hline += bm; } }
    if (g_session.stopException() != 0) hline += "  ⚠ 例外停止"; // 詳細は最下行メッセージ
    hline += std::string("  ") + "レイアウト " + std::to_string(g_layout + 1) + "/" +
             std::to_string(layout::COUNT) + " " + layout::name(g_layout);
    if (g_layout != layout::COUNT - 1) {
      std::string hidden;
      if (!g_showReg) hidden += " レジスタ";
      if (!g_showBt) hidden += " バックトレース";
      if (!g_showTh) hidden += " スレッド";
      if (!hidden.empty()) hline += "  (非表示:" + hidden + ")";
    }
  }
  if (g_session.symbolsWarming()) { // シンボル先読みの進捗（固まって見えないように）
    char w[64]; snprintf(w, sizeof(w), "  ⏳シンボル先読み %d/%d", g_session.symbolsWarmedDone(), g_session.symbolsWarmedTotal());
    hline += w;
  }
  if (g_jobRunning.load() && g_jobShowing.load()) { // 重いシンボル探索中（UI は固まらない・ESC で中止）
    char w[80]; snprintf(w, sizeof(w), "  🔍シンボル探索 %d/%d（ESC で中止）", g_jobDone.load(), g_jobTotal.load());
    hline += w;
  }
  hline += " \x1b[0m";
  g_term.putAt(0, 0, layout::fitWidth(hline, cols)); // 幅ちょうどに切る（長い @where で折り返して 1 行目を侵さないように）

  // 参照コマンドの出力オーバレイ（ページャ: ↑↓/Space/b でスクロール、ESC・q で閉じる）
  if (!g_output.empty()) {
    int top = 2, avail = std::max(1, rows - 1 - top);
    int total = (int)g_output.size();
    int maxTop = std::max(0, total - avail);
    if (g_outputTop > maxTop) g_outputTop = maxTop;
    if (g_outputTop < 0) g_outputTop = 0;
    std::string hint;
    if (g_symsActive)               // :syms の対話一覧（打鍵で曖昧フィルタ・↑↓で選択・Enter でブレイク）
      hint = "文字=絞込  ↑↓/Ctrl+F/B=選択  Enter=ブレイク(●)  Tab=並び替え  Ctrl+E=独自定義  Ctrl+U クリア  ESC 閉じる";
    else if (g_xActive && g_xNavByAddr)  // :x のアドレスナビ（表示アドレスを前後に動かす）
      hint = "↑↓ 1 行  Ctrl+F/Ctrl+B・Space/b 1 画面  Enter 次画面  ESC・q 閉じる";
    else {
      hint = g_xActive ? "Enter 続き / " : "";
      hint += "↑↓ Space/b ページ  g/G 先頭/末尾  ESC・q 閉じる";
    }
    // syms のときは現在の絞り込み語を見出しに添えて、打鍵が即反映されるのを見せる（末尾に入力位置の ▊）。
    std::string titleLine = g_outputTitle;
    if (g_symsActive) titleLine += "  絞込: " + g_symsFilter + "█";
    g_term.putAt(0, 1, "\x1b[33m" + titleLine + "\x1b[0m \x1b[2m（" + hint + "）\x1b[0m\x1b[K");
    for (int y = 0; y < avail; y++) {
      int idx = g_outputTop + y;
      std::string t = (idx < total) ? g_output[idx] : "";
      // :syms で選択中シンボルの行は反転表示（どれが選ばれているか・Enter の対象を示す）。
      bool sel = g_symsActive && idx < (int)g_symsLineSym.size() && g_symsLineSym[idx] == g_symsSel
                 && !g_symsHits.empty();
      if (sel) g_term.putAt(0, top + y, "\x1b[7m" + layout::fitWidth(t, cols) + "\x1b[0m");
      else     g_term.putAt(0, top + y, layout::fitWidth(t, cols));
    }
    g_term.clearLine(rows - 1);
    std::string foot;
    if (total > avail) { char b[64]; snprintf(b, sizeof(b), "%d–%d / %d 行", g_outputTop + 1, std::min(total, g_outputTop + avail), total); foot = b; }
    if (!g_message.empty()) foot += (foot.empty() ? "" : "    ") + g_message;
    if (!foot.empty()) g_term.putAt(0, rows - 1, layout::fitWidth("\x1b[2m" + foot + "\x1b[0m", cols));
    g_term.drawSelectionOverlay();
    updateInputCursor(cols, rows); // 出力ビューはコマンド入力中でないのでカーソルは隠れる
    g_term.flush();
    return;
  }

  if (g_state == UiState::Stopped) {
    auto L = layout::compute(g_layout, cols, rows, g_showReg, g_showBt, g_showTh);
    drawDisassembly(L.disassemble);
    drawRegisters(L.registers);
    drawBacktrace(L.backtrace);
    drawThreads(L.threads);
  } else if (g_state == UiState::Running) {
    g_term.putAt(0, 2, "(実行中。ブレイクに当たると停止します。Ctrl+C で割り込み停止)\x1b[K");
  } else {
    g_term.putAt(0, 2, ":attach <pid> / :run <パス> で開始    :help でコマンド一覧    :q で終了\x1b[K");
  }

  // 最下行: コマンド入力 or メッセージ。幅を超える長いメッセージ（長いシンボル名へのジャンプ等）は
  // fitWidth で端末幅ちょうどに切る。切らないと最終行で折り返して画面全体がスクロールし残骸化する。
  g_term.clearLine(rows - 1);
  if (g_cmdMode) {
    std::string line = ":" + g_cmdline;
    if (!g_message.empty()) line += "    \x1b[2m" + g_message + "\x1b[0m"; // 補完候補など
    g_term.putAt(0, rows - 1, layout::fitWidth(line, cols));
  }
  else if (!g_message.empty()) g_term.putAt(0, rows - 1, layout::fitWidth(g_message, cols));
  g_term.drawSelectionOverlay();
  updateInputCursor(cols, rows);
  g_term.flush();
}

// 最下行（コマンド入力行）だけを再描画する軽量版。コマンド入力中の打鍵・BS・補完では
// 画面全体の render() を呼ばず、これで最下行のみ更新する（無関係なペインを触らずチラつきを無くす）。
void renderCmdline() {
  g_term.querySize();
  int rows = g_term.rows(), cols = g_term.cols();
  g_term.clearLine(rows - 1);
  if (g_cmdMode) {
    std::string line = ":" + g_cmdline;
    if (!g_message.empty()) line += "    \x1b[2m" + g_message + "\x1b[0m"; // 補完候補など
    g_term.putAt(0, rows - 1, layout::fitWidth(line, cols));
  } else if (!g_message.empty()) g_term.putAt(0, rows - 1, layout::fitWidth(g_message, cols));
  updateInputCursor(cols, rows);
  g_term.flush();
}

// ----- プロセス選択のキー処理 -----
void handlePickerKey(int c) {
  if (c == 27) { closePicker(); render(); return; }     // ESC 即取消
  if (c == KEY_UP)    { pickerMove(-1); render(); return; }
  if (c == KEY_DOWN)  { pickerMove(+1); render(); return; }
  if (c == KEY_RIGHT) { pickerScrollH(+1); render(); return; } // 選択行の引数を右へスクロール
  if (c == KEY_LEFT)  { pickerScrollH(-1); render(); return; }
  if (c == '\r' || c == '\n') {
    auto f = pickerFiltered();
    if (!f.empty() && g_pickSel >= 0 && g_pickSel < (int)f.size()) {
      pid_t pid = f[g_pickSel]->pid;
      closePicker();
      doAttach(pid);
    } else {
      closePicker();
    }
    render();
    return;
  }
  if (c == 16) { pickerMove(-1); render(); return; }  // Ctrl-P 行↑
  if (c == 14) { pickerMove(+1); render(); return; }  // Ctrl-N 行↓
  if (c == 6)  { pickerPage(+1); render(); return; } // Ctrl-f 次ページ
  if (c == 2)  { pickerPage(-1); render(); return; } // Ctrl-b 前ページ
  if (c == 127 || c == 8) {                           // Backspace
    if (!g_pickFilter.empty()) g_pickFilter.pop_back();
    g_pickSel = 0; g_pickTop = 0; g_pickHScroll = 0; render(); return;
  }
  if (c >= 0x20 && c < 0x7f) {                         // 文字入力でフィルタ
    g_pickFilter.push_back((char)c);
    g_pickSel = 0; g_pickTop = 0; g_pickHScroll = 0; render(); return;
  }
}

// 1 個の値を書式 fmt・サイズ size で整形（x:16進 d:符号付 u:符号無 o:8進 t:2進 c:文字 a:アドレス f:浮動小数）
std::string formatValue(uint64_t v, char fmt, int size) {
  if (size < 8) v &= (size == 1 ? 0xFFULL : size == 2 ? 0xFFFFULL : 0xFFFFFFFFULL);
  char b[96];
  switch (fmt) {
    case 'd': { // 符号付（size から符号拡張）
      uint64_t sv = v;
      if (size < 8) { uint64_t sign = 1ULL << (size*8 - 1); if (v & sign) sv = v | ~((1ULL<<(size*8))-1); }
      snprintf(b, sizeof(b), "%lld", (long long)sv); break;
    }
    case 'u': snprintf(b, sizeof(b), "%llu", (unsigned long long)v); break;
    case 'o': snprintf(b, sizeof(b), "0%llo", (unsigned long long)v); break;
    case 't': { std::string s; for (int i = size*8 - 1; i >= 0; i--) { s += ((v>>i)&1) ? '1' : '0'; if (i && i%8==0) s += ' '; } return s; }
    case 'c': { uint8_t c = (uint8_t)(v & 0xFF);
      if (c >= 0x20 && c < 0x7f) snprintf(b, sizeof(b), "0x%02x '%c'", c, (char)c);
      else snprintf(b, sizeof(b), "0x%02x", c); break; }
    case 'a': { std::string w = g_session.describe(v); snprintf(b, sizeof(b), "0x%llx", (unsigned long long)v); return std::string(b) + (w.empty() ? "" : ("  " + w)); }
    case 'f': { if (size == 4) { float f; uint32_t u=(uint32_t)v; memcpy(&f,&u,4); snprintf(b,sizeof(b),"%g",(double)f); } else { double d; memcpy(&d,&v,8); snprintf(b,sizeof(b),"%g",d); } break; }
    case 'x': default: snprintf(b, sizeof(b), "0x%0*llx", size*2, (unsigned long long)v); break;
  }
  return b;
}

// addr から len バイトを「読めない範囲があってもエラーにせず」読む。ページ境界ごとにプローブし、
// 読めたバイトは readable[i]=1、読めない（未マップ等の）ページは 0 のまま（buf はゼロ）。
// mach_vm_read_overwrite はページ単位で全か無なので、ページを跨がないチャンクに割って読む。
// 1 バイトでも読めれば（穴があっても）表示を続けられるようにするための下請け。
void readMemoryTolerant(uint64_t addr, uint8_t* buf, std::vector<char>& readable, size_t len) {
  readable.assign(len, 0);
  int ps = getpagesize(); if (ps <= 0) ps = 4096;
  size_t i = 0;
  while (i < len) {
    uint64_t a = addr + i;
    size_t toEnd = (size_t)ps - (size_t)(a % (uint64_t)ps); // 次のページ境界まで（チャンクはページを跨がない）
    size_t chunk = std::min(len - i, toEnd);
    size_t got = 0;
    if (g_session.target().readMemory(a, buf + i, chunk, &got) && got == chunk)
      for (size_t k = 0; k < chunk; k++) readable[i + k] = 1;
    i += chunk;
  }
}

// ===== DWARF 型による構造体ダンプ（:struct） =====
// typedef/const/volatile を剥がして実体の型へ。循環防止にガード付き。
static const DwType* dwStrip(const DwarfTypes* tt, const DwType* t) {
  for (int g = 0; t && g < 64; g++) {
    if (t->kind == DwType::Typedef || t->kind == DwType::Const || t->kind == DwType::Volatile)
      t = tt->at(t->ref);
    else break;
  }
  return t;
}
// 型の表示名（int / unsigned int / char * / struct Foo / Foo[8] など）。
static std::string dwTypeName(const DwarfTypes* tt, const DwType* t, int depth = 0) {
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
// 型のバイトサイズ（配列は要素サイズ×個数）。
static uint64_t dwSizeOf(const DwarfTypes* tt, const DwType* t) {
  const DwType* s = dwStrip(tt, t);
  if (!s) return 0;
  if (s->kind == DwType::Array) { uint64_t es = dwSizeOf(tt, tt->at(s->ref)); return es * s->arrayCount; }
  return s->byteSize;
}
static uint64_t dwReadUInt(const uint8_t* p, int n) { uint64_t v = 0; for (int i = 0; i < n && i < 8; i++) v |= (uint64_t)p[i] << (8*i); return v; }
// 基本型/ポインタ/enum のスカラ値を整形。addr は（ポインタ注記 describe 用の）この値の所在。
static std::string dwFormatScalar(const DwarfTypes* tt, const DwType* s, const uint8_t* p, uint64_t addr) {
  char b[160];
  if (s->kind == DwType::Pointer) {
    uint64_t v = dwReadUInt(p, s->byteSize ? (int)s->byteSize : 8);
    std::string w = v ? g_session.describe(v) : std::string();
    snprintf(b, sizeof(b), "0x%llx", (unsigned long long)v);
    return std::string(b) + (w.empty() ? "" : ("  " + w));
  }
  if (s->kind == DwType::Enum) {
    int n = s->byteSize ? (int)s->byteSize : 4;
    uint64_t u = dwReadUInt(p, n); int64_t sv = u;
    if (n < 8 && (u & (1ULL << (n*8 - 1)))) sv = u | ~((1ULL << (n*8)) - 1); // 符号拡張
    for (const auto& e : s->enums) if (e.value == sv) return e.name + " (" + std::to_string(sv) + ")";
    return std::to_string(sv);
  }
  // Base
  int n = s->byteSize ? (int)s->byteSize : 4;
  uint64_t u = dwReadUInt(p, n);
  switch (s->encoding) {
    case 0x02: return u ? "true" : "false";                          // boolean
    case 0x04: { if (n == 4) { float f; uint32_t x=(uint32_t)u; memcpy(&f,&x,4); snprintf(b,sizeof(b),"%g",(double)f); } // float
                 else { double d; memcpy(&d,&u,8); snprintf(b,sizeof(b),"%g",d); } return b; }
    case 0x06: case 0x08: { uint8_t c=(uint8_t)u;                    // signed/unsigned char
                 if (c>=0x20 && c<0x7f) snprintf(b,sizeof(b),"0x%02x '%c'",c,(char)c); else snprintf(b,sizeof(b),"0x%02x",c); return b; }
    case 0x05: { int64_t sv=u; if (n<8 && (u & (1ULL<<(n*8-1)))) sv = u | ~((1ULL<<(n*8))-1);  // signed
                 snprintf(b,sizeof(b),"%lld (0x%llx)",(long long)sv,(unsigned long long)u); return b; }
    case 0x07: snprintf(b,sizeof(b),"%llu (0x%llx)",(unsigned long long)u,(unsigned long long)u); return b; // unsigned
    case 0x01: snprintf(b,sizeof(b),"0x%llx",(unsigned long long)u); return b;                   // address
    default:   snprintf(b,sizeof(b),"0x%llx",(unsigned long long)u); return b;
  }
}
// 文字型か（char 配列を文字列表示する判定）。
static bool dwIsCharBase(const DwType* s) {
  return s && s->kind == DwType::Base && (s->encoding == 0x06 || s->encoding == 0x08 ||
         (s->byteSize == 1 && (s->name == "char" || s->name == "signed char" || s->name == "unsigned char")));
}
static const int kDwMaxDepth = 6, kDwArrayCap = 32, kDwLineCap = 4000;
// 1 つの値（スカラ/構造体/共用体/配列）を off から整形して out へ。label は見出し（メンバ行頭）。
static void dwEmit(std::vector<std::string>& out, const DwarfTypes* tt, const DwType* t,
                   const uint8_t* buf, const std::vector<char>& ok, size_t off, uint64_t baseAddr,
                   const std::string& label, int indent, int depth) {
  if ((int)out.size() >= kDwLineCap) return;
  std::string pad(indent, ' ');
  const DwType* s = dwStrip(tt, t);
  if (!s) { out.push_back(pad + label + " = <型不明>"); return; }
  if (s->kind == DwType::Struct || s->kind == DwType::Union || s->kind == DwType::Class) {
    out.push_back(pad + label + " {");
    if (depth >= kDwMaxDepth) { out.push_back(pad + "  …（深さ上限）"); out.push_back(pad + "}"); return; }
    // 基底クラス（継承）を先に展開。基底型自身も bases を持つので、親の親以上／多重継承は
    // この再帰で自然に辿られ、オフセットは off+基底オフセットで合成される。仮想基底だけは
    // オフセットが実行時 vtable 依存で未確定なのでラベルのみ出す（値は展開しない）。
    for (const auto& bse : s->bases) {
      const DwType* bt = tt->at(bse.type);
      std::string bname = dwTypeName(tt, bt);
      if (bse.isVirtual) {
        out.push_back(pad + "  [仮想基底 " + bname + " @実行時vtable依存・省略]");
        continue;
      }
      char hb[160]; snprintf(hb, sizeof(hb), "[基底 %s @+0x%llx]", bname.c_str(), (unsigned long long)bse.offset);
      dwEmit(out, tt, bt, buf, ok, off + bse.offset, baseAddr, hb, indent + 2, depth + 1);
      if ((int)out.size() >= kDwLineCap) { out.push_back(pad + "  …（出力上限）"); break; }
    }
    for (const auto& m : s->members) {
      std::string nm = m.name.empty() ? std::string("(無名)") : m.name;
      char hb[96]; snprintf(hb, sizeof(hb), "+0x%llx %s", (unsigned long long)m.offset, dwTypeName(tt, tt->at(m.type)).c_str());
      std::string mlabel = std::string(hb) + " " + nm;
      if (m.isBit) { // ビットフィールド: データからビット抽出
        // data_bit_offset は構造体先頭からの絶対ビット位置（DWARF4+。data_member_location は 0 が多い）。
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
      dwEmit(out, tt, tt->at(m.type), buf, ok, off + m.offset, baseAddr, mlabel, indent + 2, depth + 1);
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
    if (dwIsCharBase(es)) { // char 配列 → 文字列
      std::string str; bool rdok = true;
      for (uint64_t i = 0; i < cnt && i < 4096; i++) { size_t bi = off + i; if (bi >= ok.size() || !ok[bi]) { rdok = false; break; }
        uint8_t c = buf[bi]; if (c == 0) break; str += (c >= 0x20 && c < 0x7f) ? (char)c : '.'; }
      out.push_back(pad + label + " = \"" + str + "\"" + (rdok ? "" : " …<一部読めない>"));
      return;
    }
    out.push_back(pad + label + " {");
    if (depth >= kDwMaxDepth || esz == 0) { out.push_back(pad + "  …"); out.push_back(pad + "}"); return; }
    for (uint64_t i = 0; i < cnt && i < kDwArrayCap; i++) {
      dwEmit(out, tt, elem, buf, ok, off + (size_t)(i*esz), baseAddr, "[" + std::to_string(i) + "]", indent + 2, depth + 1);
      if ((int)out.size() >= kDwLineCap) break;
    }
    if (cnt > kDwArrayCap) out.push_back(pad + "  …（" + std::to_string(cnt) + " 要素中 " + std::to_string(kDwArrayCap) + " まで）");
    out.push_back(pad + "}");
    return;
  }
  // スカラ（基本型/ポインタ/enum）
  uint64_t sz = s->byteSize ? s->byteSize : (s->kind == DwType::Pointer ? 8 : 4);
  bool rdok = true;
  for (uint64_t i = 0; i < sz; i++) { size_t bi = off + i; if (bi >= ok.size() || !ok[bi]) { rdok = false; break; } }
  out.push_back(pad + label + " = " + (rdok ? dwFormatScalar(tt, s, buf + off, baseAddr + off) : std::string("<読めない>")));
}

// gdb 風メモリ検査。spec = "[個数][書式][サイズ]"（例: 4xg / 8c / 10i / s）。結果を g_output へ。
void examineMemory(const std::string& spec, uint64_t addr) {
  int count = 0; char fmt = 'x'; int size = 0; size_t i = 0;
  while (i < spec.size() && spec[i] >= '0' && spec[i] <= '9') { count = count*10 + (spec[i]-'0'); i++; }
  for (; i < spec.size(); i++) {
    char c = spec[i];
    if (c=='b') size=1; else if (c=='h') size=2; else if (c=='w') size=4; else if (c=='g') size=8;
    else if (c=='x'||c=='d'||c=='u'||c=='o'||c=='t'||c=='c'||c=='i'||c=='s'||c=='f'||c=='a') fmt=c;
    else { g_message = std::string("不明な書式指定: ") + c + "（書式 x/d/u/o/t/c/i/s/f/a, サイズ b/h/w/g）"; return; }
  }
  if (count <= 0) count = (fmt=='c') ? 32 : (fmt=='s') ? 4 : 8;
  if (size <= 0) size = (fmt=='c') ? 1 : 8;
  if (fmt=='c') size = 1;
  if (fmt=='f' && size < 4) size = 8;

  g_output.clear();
  char th[96];

  if (fmt == 'i') { // 逆アセンブル count 命令
    std::vector<uint8_t> code((size_t)count * 16 + 16, 0); size_t got = 0;
    g_session.target().readMemory(addr, code.data(), code.size(), &got);
    g_session.maskBreakpoints(addr, code.data(), got);
    Disassembler dis(g_session.arch());
    auto insns = dis.disasm(code.data(), got, addr, count);
    snprintf(th, sizeof(th), "逆アセンブル 0x%llx （%d 命令）", (unsigned long long)addr, count); g_outputTitle = th;
    for (const auto& in : insns) {
      const Image* im = g_baseRelative ? g_session.images().byAddress(in.address) : nullptr;
      uint64_t dispAddr = (g_baseRelative && im) ? (in.address - im->loadAddr) : in.address;
      std::string adisp = g_anchorValid ? fmtAddr(in.address) : ("0x" + [&]{ char h[16]; snprintf(h, sizeof(h), "%012llx", (unsigned long long)dispAddr); return std::string(h); }());
      char line[256]; snprintf(line, sizeof(line), "%s  %-7s %s", adisp.c_str(), in.mnemonic.c_str(), in.opStr.c_str());
      std::string s(line);
      if (in.hasCallTarget) { std::string t = g_session.symbolName(in.callTarget); if (!t.empty()) s += "  ; " + t; }
      g_output.push_back(s);
    }
    g_xNextAddr = insns.empty() ? addr : (insns.back().address + insns.back().size); // 継続先
    g_xNavByAddr = false; // 逆アセンブルはアドレスナビ対象外（Enter で続き）
    return;
  }

  if (fmt == 's') { // null 終端文字列を count 本
    snprintf(th, sizeof(th), "文字列 0x%llx", (unsigned long long)addr); g_outputTitle = th;
    for (int k = 0; k < count; k++) {
      std::string str; uint8_t c = 0; uint64_t a = addr; int n = 0;
      for (; n < 4096; n++) { if (!g_session.target().readMemory(a + n, &c, 1)) { c = 0; break; } if (c == 0) break;
        str += (c >= 0x20 && c < 0x7f) ? (char)c : '.'; }
      g_output.push_back(fmtAddr(a, 12) + "  \"" + str + "\"");
      addr = a + n + 1;
    }
    g_xNextAddr = addr; // 最後の文字列の次（継続先）
    g_xNavByAddr = false; // 文字列はアドレスナビ対象外（Enter で続き）
    return;
  }

  // 数値 / 文字（読めないバイトを含む値は ** で示す。エラーにせずスクロールを止めない）
  size_t total = (size_t)count * size;
  std::vector<uint8_t> buf(total, 0); std::vector<char> ok;
  readMemoryTolerant(addr, buf.data(), ok, total);
  g_session.maskBreakpoints(addr, buf.data(), total); // ソフトブレイクの INT3/BRK を元バイトへ戻す（x/i と同じ）
  snprintf(th, sizeof(th), "メモリ 0x%llx  /%d%c%c", (unsigned long long)addr, count, fmt,
           size==1?'b':size==2?'h':size==4?'w':'g'); g_outputTitle = th;
  int perLine = (fmt=='a') ? 1 : size>=8 ? 2 : size>=4 ? 4 : size>=2 ? 8 : 8;
  for (int idx = 0; idx < count; ) {
    std::string s = fmtAddr(addr + (size_t)idx*size, 12) + "  ";
    for (int j = 0; j < perLine && idx < count; j++, idx++) {
      bool allok = true; for (int bb = 0; bb < size; bb++) if (!ok[(size_t)idx*size + bb]) { allok = false; break; }
      if (allok) {
        uint64_t v = 0; for (int bb = 0; bb < size; bb++) v |= (uint64_t)buf[(size_t)idx*size + bb] << (8*bb);
        s += formatValue(v, fmt, size) + "  ";
      } else {
        s += "**  "; // 読めないバイトを含む値
      }
    }
    g_output.push_back(s);
  }
  g_xNextAddr = addr + (size_t)count * size; // 継続先
  g_xCurAddr = addr; g_xRowBytes = std::max(1, perLine * size); g_xPageBytes = std::max(1, (int)total); g_xNavByAddr = true; // アドレスナビ有効
}

// サイズ無指定の :x で使う既定バイト数。対話(TUI)では出力オーバレイの可視行数ぶん
// （1 行 16 バイト）＝画面いっぱい。バッチ(-b)は出力安定のため従来どおり 64（スキル/スクリプト互換）。
int defaultDumpBytes() {
  if (!g_interactive) return 64;
  int lines = std::max(1, g_term.rows() - 3); // オーバレイ: title 1 行＋フッタ 1 行を除いた可視行数
  return std::max(64, lines * 16);
}

// 従来の 16 進＋ASCII ダンプ。bytes バイト表示し、継続先アドレスを覚える。
void classicDump(uint64_t addr, int bytes) {
  if (bytes < 1) bytes = 1; if (bytes > 4096) bytes = 4096;
  // 読めない範囲があってもエラーにせず読む（未マップのバイトは ** で示す）。スクロールを止めない。
  std::vector<uint8_t> buf(bytes, 0); std::vector<char> ok;
  readMemoryTolerant(addr, buf.data(), ok, (size_t)bytes);
  g_session.maskBreakpoints(addr, buf.data(), (size_t)bytes); // ソフトブレイクの INT3/BRK を元バイトへ戻す（x/i と同じ）
  g_output.clear(); char th[64]; snprintf(th, sizeof(th), "メモリ 0x%llx (%d バイト)", (unsigned long long)addr, bytes); g_outputTitle = th;
  for (int i = 0; i < bytes; i += 16) {
    std::string s = fmtAddr(addr + (size_t)i, 12) + "  "; std::string asc;
    for (int j = 0; j < 16; j++) {
      if (i + j < bytes) {
        if (ok[i+j]) { char hx[4]; snprintf(hx, sizeof(hx), "%02x ", buf[i+j]); s += hx; uint8_t c = buf[i+j]; asc += (c>=0x20&&c<0x7f) ? (char)c : '.'; }
        else { s += "** "; asc += '?'; }  // 読めなかったバイト
      } else s += "   ";
      if (j == 7) s += " ";
    }
    g_output.push_back(s + " |" + asc + "|");
  }
  g_xNextAddr = addr + (size_t)bytes; // 継続先
  g_xCurAddr = addr; g_xRowBytes = 16; g_xPageBytes = std::max(16, bytes); g_xNavByAddr = true; // アドレスナビ有効
}

// 1 行を表示幅 width ごとに折り返して out へ積む（オーバレイが fitWidth で右端を切るのを防ぐ）。
// 2 行目以降は contIndent 桁ぶん字下げ（アドレス幅に揃える）。全角も表示幅で正しく折る（layout::glyphs 利用）。
void pushWrapped(std::vector<std::string>& out, const std::string& line, int width, int contIndent) {
  if (width < 8) width = 8;
  if (contIndent < 0 || contIndent > width - 4) contIndent = 0;
  auto gl = layout::glyphs(line);
  std::string indent(contIndent, ' ');
  std::string cur; int w = 0; bool first = true; int budget = width; // 1 行目は全幅、以降は字下げぶん引く
  for (const auto& g : gl) {
    if (w + g.second > budget && !cur.empty()) {
      out.push_back((first ? std::string() : indent) + cur);
      first = false; cur.clear(); w = 0; budget = width - contIndent;
    }
    cur += g.first; w += g.second;
  }
  out.push_back((first ? std::string() : indent) + cur);
}

// 曖昧（部分列）照合: pat の各文字が hay の中に順序を保って現れれば真（fzf 風）。両方小文字前提。
// 部分一致（連続）より緩く、"prf" で "printf" を拾える。空パターンは常に真。
static bool fuzzySubseq(const std::string& hay, const std::string& pat) {
  if (pat.empty()) return true;
  size_t j = 0;
  for (size_t i = 0; i < hay.size() && j < pat.size(); i++)
    if (hay[i] == pat[j]) j++;
  return j == pat.size();
}

// 絞り込みキーワードを空白区切りの語に分け、各語が表示名かマングル名のどちらかの部分列であれば一致
//（AND）。語が無ければ全件。名前とマングル名は別々に当てる（連結しない）。
static bool symsFilterMatch(const SymEntry& e, const std::string& filterLower) {
  size_t i = 0, n = filterLower.size();
  while (i < n) {
    while (i < n && filterLower[i] == ' ') i++;
    size_t s = i; while (i < n && filterLower[i] != ' ') i++;
    if (i > s) {
      std::string tok = filterLower.substr(s, i - s);
      if (!fuzzySubseq(e.lname, tok) && !fuzzySubseq(e.lmangled, tok)) return false;
    }
  }
  return true;
}

// g_symsAll（キャッシュ済み）から現在の g_symsFilter / g_symsSort で g_output を組み直す。
// アドレス順は（独自定義＝注釈を含めて）アドレス昇順に並べ替え、名前順は表示名で昇順に並べ替える。
// 各行には選択・ブレイクのため、行頭にブレイク印（●）と独自定義印（*）の桁を付ける。
// g_symsHits/g_symsSymLine/g_symsLineSym に選択・スクロール用の対応を記録する。選択位置は保つ
//（範囲外なら丸める）。スクロール（g_outputTop）はここでは触らない＝呼び出し側が制御する。
void symsRebuild() {
  std::string lf = g_symsFilter;
  std::transform(lf.begin(), lf.end(), lf.begin(), [](unsigned char c){ return (char)std::tolower(c); });
  g_symsHits.clear(); g_symsHits.reserve(g_symsAll.size());
  size_t customAll = 0;
  for (const auto& e : g_symsAll) {
    if (e.custom) customAll++;
    if (e.custom && !g_symsShowCustom) continue;      // 独自定義を除外中
    if (symsFilterMatch(e, lf)) g_symsHits.push_back(&e);
  }
  if (g_symsSort == 1) // 名前順（表示名で昇順。同名はアドレス順で安定化）
    std::stable_sort(g_symsHits.begin(), g_symsHits.end(), [](const SymEntry* a, const SymEntry* b){
      if (a->name != b->name) return a->name < b->name; return a->addr < b->addr; });
  else                 // アドレス順（独自定義と元シンボルを混ぜて正しく昇順に。注釈が末尾に残らないよう明示整列）
    std::stable_sort(g_symsHits.begin(), g_symsHits.end(), [](const SymEntry* a, const SymEntry* b){ return a->addr < b->addr; });
  // 選択位置を有効範囲に丸める
  if (g_symsHits.empty()) g_symsSel = 0;
  else if (g_symsSel >= (int)g_symsHits.size()) g_symsSel = (int)g_symsHits.size() - 1;
  if (g_symsSel < 0) g_symsSel = 0;
  g_output.clear(); g_symsLineSym.clear();
  g_symsSymLine.assign(g_symsHits.size(), 0);
  for (size_t i = 0; i < g_symsHits.size(); i++) {
    const SymEntry* e = g_symsHits[i];
    const Breakpoint* ub = g_session.breaks().userAt(e->addr); // 既にブレイクがあるか（印で表す）
    // 行頭の印: 無=空 / SW 有効=● / HW 有効=◆ / 無効=○(SW)・◇(HW)。色は付けない（選択の反転表示と
    // 幅計算を乱さないため。種類は字形で分かる）。その後に独自定義印（*/空）・アドレス・名前。
    const char* bpm = " ";
    if (ub) bpm = !ub->enabled ? (ub->hw ? "◇" : "○") : (ub->hw ? "◆" : "●");
    char b[400]; snprintf(b, sizeof(b), "%s 0x%012llx %c %s",
                          bpm, (unsigned long long)e->addr, e->custom ? '*' : ' ', e->name.c_str());
    g_symsSymLine[i] = (int)g_output.size();
    size_t before = g_output.size();
    pushWrapped(g_output, b, g_term.cols(), 18); // 長い名前も折り返して全部見せる（2 行目以降は字下げ）
    for (size_t L = before; L < g_output.size(); L++) g_symsLineSym.push_back((int)i); // 各行→シンボル索引
  }
  const char* sortName = g_symsSort == 1 ? "名前順" : "アドレス順";
  char th[256];
  if (customAll > 0)
    snprintf(th, sizeof(th), "%s のシンボル %zu/%zu 個  [並び: %s]  [* 独自定義 %zu 個: %s]",
             g_symsImgName.c_str(), g_symsHits.size(), g_symsAll.size(), sortName,
             customAll, g_symsShowCustom ? "表示" : "除外");
  else
    snprintf(th, sizeof(th), "%s のシンボル %zu/%zu 個  [並び: %s]",
             g_symsImgName.c_str(), g_symsHits.size(), g_symsAll.size(), sortName);
  g_outputTitle = th;
  if (g_output.empty()) { g_output.push_back(g_symsFilter.empty() ? "(シンボルなし)" : "(一致なし)"); g_symsLineSym.push_back(-1); }
}

// 選択中シンボルの行が画面に入るよう g_outputTop を調整する（avail=本文の表示可能行数）。
void symsEnsureVisible(int avail) {
  if (g_symsHits.empty() || g_symsSel < 0 || g_symsSel >= (int)g_symsSymLine.size()) return;
  int start = g_symsSymLine[g_symsSel];
  int end = (g_symsSel + 1 < (int)g_symsSymLine.size()) ? g_symsSymLine[g_symsSel + 1] - 1
                                                        : (int)g_output.size() - 1;
  if (g_outputTop > start) g_outputTop = start;        // 上に隠れている → 上へ
  if (end >= g_outputTop + avail) g_outputTop = end - avail + 1; // 下に隠れている → 下へ
  int maxTop = std::max(0, (int)g_output.size() - avail);
  if (g_outputTop > maxTop) g_outputTop = maxTop;
  if (g_outputTop < 0) g_outputTop = 0;
}

// 直近の examine（書式/バイト数）を g_xNextAddr から続けて表示する。
void xContinue() {
  if (g_xSpec.empty()) classicDump(g_xNextAddr, g_xClassicBytes);
  else examineMemory(g_xSpec, g_xNextAddr);
  g_outputTop = 0; // 新しいチャンクは先頭から
  if (!g_output.empty()) g_xActive = true;
}

// :x オーバレイのアドレスナビ: 指定アドレスで同じ書式/サイズで読み直す（画面はそのアドレス先頭から）。
// 読めないアドレス（境界越え等）なら classicDump/examineMemory が g_message を立てて現状維持する。
void xShowAt(uint64_t addr) {
  if (g_xSpec.empty()) classicDump(addr, g_xClassicBytes);
  else examineMemory(g_xSpec, addr);
  g_outputTop = 0;
  if (!g_output.empty()) g_xActive = true;
}

// "a,b,c" を最大 maxParts 個に分割（式にカンマは無い前提）。余り（パス等）は最後の要素に残す。
std::vector<std::string> splitComma(const std::string& s, int maxParts) {
  std::vector<std::string> out; size_t i = 0;
  while ((int)out.size() < maxParts - 1) {
    size_t c = s.find(',', i);
    if (c == std::string::npos) break;
    out.push_back(s.substr(i, c - i)); i = c + 1;
  }
  out.push_back(s.substr(i));
  return out;
}
std::string trimStr(const std::string& s) {
  size_t a = s.find_first_not_of(" \t"); if (a == std::string::npos) return "";
  size_t b = s.find_last_not_of(" \t"); return s.substr(a, b - a + 1);
}

// [start, start+size) を 64KB ずつ読み、0 以外のバイトを「データ領域」に束ねて返す。
// 非 0 の間に挟まる 0 が gap バイト未満なら同一領域として続け、0 が gap バイト以上続いたら
// 領域を切る（0 に戻った扱い）。各領域は先頭 16 バイトのプレビューも持つ。読めない領域で打ち切り。
struct NzRegion { uint64_t addr = 0; uint64_t len = 0; uint8_t preview[16] = {}; int previewLen = 0; };
struct NzScan { std::vector<NzRegion> regions; uint64_t nonZero = 0; uint64_t scanned = 0; bool truncated = false; };
NzScan scanNonZero(uint64_t start, uint64_t size, uint64_t gap) {
  if (gap < 1) gap = 1;
  NzScan r;
  std::vector<uint8_t> buf(64 * 1024);
  uint64_t off = 0;
  bool open = false; uint64_t regStart = 0, lastNZ = 0, zeroRun = 0;
  NzRegion cur;
  auto closeRegion = [&]() {
    if (!open) return;
    cur.addr = regStart; cur.len = (lastNZ + 1) - regStart;
    cur.previewLen = (int)std::min<uint64_t>(cur.len, 16);
    r.regions.push_back(cur); open = false;
  };
  while (off < size) {
    size_t chunk = (size_t)std::min<uint64_t>(buf.size(), size - off);
    size_t got = 0;
    g_session.target().readMemory(start + off, buf.data(), chunk, &got);
    for (size_t i = 0; i < got; i++) {
      uint64_t p = start + off + i; uint8_t b = buf[i]; r.scanned++;
      if (b) {
        if (!open) { open = true; regStart = p; cur = NzRegion{}; }
        lastNZ = p; zeroRun = 0; r.nonZero++;
      } else if (open) {
        if (++zeroRun >= gap) { closeRegion(); continue; }
      }
      if (open) { uint64_t rel = p - regStart; if (rel < 16) cur.preview[rel] = b; } // 先頭16Bをプレビュー
    }
    if (got < chunk) { r.truncated = true; break; } // 読めない領域に到達
    off += chunk;
  }
  closeRegion();
  return r;
}
// 有効な syscall / Mach トラップ名を列挙して出力ペインへ（:scwatch list / :scstop list の実体）。
// filter の書式は scwatch/scstop の名前指定と同じ（""/"<語>"/"mach"/"mach:<語>"）で、ここでは
// 部分一致検索として使える。別ドキュメントを見ずにツール内で有効名を確認するための機能。
void showSyscallNames(const std::string& filter) {
  std::vector<std::string> bsd, mach;
  std::string err;
  if (!Session::syscallNames(filter, bsd, mach, err)) { g_message = "名前一覧の取得に失敗: " + err; return; }
  int cols = g_term.cols(); if (cols < 40) cols = 80; // バッチ等で未取得なら 80 と見なす
  g_output.clear();
  // 1 グループを、最長名に合わせた等幅カラムで端末幅に収めて出す。
  auto emit = [&](const std::string& head, const std::vector<std::string>& v, const std::string& prefix) {
    g_output.push_back(head);
    if (v.empty()) { g_output.push_back("  (該当なし)"); return; }
    size_t maxw = 0; for (const auto& s : v) maxw = std::max(maxw, prefix.size() + s.size());
    int colw = (int)maxw + 2;
    int ncol = std::max(1, (cols - 2) / colw); // 先頭 2 字インデント
    for (size_t i = 0; i < v.size(); i += ncol) {
      std::string line = "  ";
      for (size_t j = i; j < i + (size_t)ncol && j < v.size(); ++j) {
        char b[160]; snprintf(b, sizeof(b), "%-*s", colw, (prefix + v[j]).c_str()); line += b;
      }
      while (!line.empty() && line.back() == ' ') line.pop_back();
      g_output.push_back(line);
    }
  };
  // filter が mach 指定なら Mach のみ、それ以外は両方（語指定は両プロバイダを横断検索）。
  bool machOnly = (filter == "mach" || filter.rfind("mach:", 0) == 0);
  std::string shown = (filter.empty() || filter == "all") ? "" : (" 「" + filter + "」");
  g_outputTitle = "利用可能な syscall / Mach トラップ名" + shown +
                  "  （:scwatch <名前> / :scstop <名前> で使用）";
  if (!machOnly) emit("BSD syscall (" + std::to_string(bsd.size()) + "):", bsd, "");
  emit("Mach トラップ (" + std::to_string(mach.size()) + "):", mach, "mach:");
}

// HEX 文字列（空白無視）→ バイト列。空・奇数長・不正文字で false。
bool parseHexBytes(const std::string& in, std::vector<uint8_t>& out) {
  std::string h; for (char c : in) if (!std::isspace((unsigned char)c)) h += c;
  if (h.empty() || h.size() % 2) return false;
  auto nib = [](char c) -> int { if (c>='0'&&c<='9') return c-'0'; if (c>='a'&&c<='f') return c-'a'+10; if (c>='A'&&c<='F') return c-'A'+10; return -1; };
  for (size_t i = 0; i < h.size(); i += 2) { int hi = nib(h[i]), lo = nib(h[i+1]); if (hi<0||lo<0) return false; out.push_back((uint8_t)(hi*16+lo)); }
  return true;
}

// ----- コマンド実行 -----
// シンボル式 expr を評価し、完了したら apply(ok, addr, err) を呼ぶ。
// TUI では別スレッドで評価して UI を固めない（重い全画像探索は進捗表示＋ESC 中止可）。
// バッチではイベントループが無いのでその場で同期評価して即 apply する。
void evalAsync(const std::string& expr,
               std::function<void(bool, uint64_t, const std::string&)> apply) {
  // 表示中スレッドのレジスタ状態をメインスレッドで取っておく（$reg がそのスレッドを見るように）。
  // 別スレッド評価に渡すのでコピー（値）で保持する。
  std::vector<uint8_t> regSnap = viewRegSnapshot();
  if (!g_interactive || g_forceSyncEval) { // バッチ or 同期強制（autocmd 適用中）: その場で評価
    Expression ex(g_session);
    ex.setRegState(regSnap);
    uint64_t a = 0; std::string e;
    bool ok = ex.eval(expr, a, e);
    apply(ok, a, e);
    return;
  }
  if (g_jobRunning.load()) { g_message = "処理中です（ESC で中止）"; return; }
  g_jobCancel = false; g_jobShowing = false; g_jobDone = 0; g_jobTotal = 0;
  g_jobApply = std::move(apply);
  g_jobRunning = true;
  g_jobThread = std::thread([expr, regSnap]() {
    Expression ex(g_session);
    ex.setRegState(regSnap);
    ex.setAsync(&g_jobCancel, [](int done, int total) {
      g_jobDone.store(done); g_jobTotal.store(total);
      g_jobShowing.store(true);          // 重い探索に入った → 進捗表示を有効化
      g_queue.push({Event::Progress, 0}); // メインに再描画を促す
    });
    uint64_t a = 0; std::string e;
    bool ok = false;
    try { ok = ex.eval(expr, a, e); }
    catch (const std::exception& ex2) { ok = false; e = std::string("内部エラー: ") + ex2.what(); }
    catch (...) { ok = false; e = "内部エラー（不明）"; }
    g_jobOk = ok; g_jobAddr = a; g_jobErr = e;
    g_queue.push({Event::JobDone, 0});    // メインが結果を適用
  });
}

// エラー文が「未ロードゆえ解決できない」系か（ライブラリ未ロード or どのイメージにもまだ無い）。
// 「<img> に無い」（ロード済みなのに不在）や構文エラーは予約対象にしない。
static bool isUnresolvedSymError(const std::string& err) {
  return err.find("見つからない") != std::string::npos;
}

// b/bh/w の式が未ロードで解決できなかったとき予約する。表示用の予約番号(P<n>)を返す。
static int reserveNameBp(const std::string& expr, int kind, int watchSize, bool onR, bool onW, bool oneshot) {
  PendingNameBp p;
  p.pid = ++g_pendingNameSeq;
  p.expr = trimStr(expr);
  p.kind = kind; p.watchSize = watchSize; p.onR = onR; p.onW = onW; p.oneshot = oneshot;
  g_pendingName.push_back(p);
  g_pendingImgCount = g_session.images().images().size(); // 次に dlopen が起きるまで再評価しない
  return p.pid;
}

// 予約のうち、いま式が解決できるものを張る。イメージ構成が増えた時だけ評価する（全走査の無駄打ち回避）。
// 返り値=今回張れた件数。onStoppedEvent と dlopen 内部停止から呼ぶ。
int applyPendingNameBreakpoints() {
  if (g_pendingName.empty()) return 0;
  size_t n = g_session.images().images().size();
  if (n == g_pendingImgCount) return 0; // イメージ構成が不変＝解決状況も不変
  g_pendingImgCount = n;
  int applied = 0; bool anyHw = false;
  std::vector<PendingNameBp> still;
  for (auto& p : g_pendingName) {
    Expression ex(g_session); // 同期評価（module!name は 1 イメージで速い。予約件数も少ない）
    uint64_t addr = 0; std::string eerr;
    if (!ex.eval(p.expr, addr, eerr)) { still.push_back(p); continue; } // まだ解決できない
    const Breakpoint* nb = nullptr;
    if (p.kind == 2)      { nb = g_session.breaks().addWatch(addr, p.watchSize, p.onR, p.onW); anyHw = true; }
    else if (p.kind == 1) { nb = g_session.breaks().addHw(addr, p.oneshot); anyHw = true; }
    else                  { nb = g_session.breaks().add(addr, p.oneshot); }
    if (nb) applied++;
    else    still.push_back(p); // 空き DR 無し等 → 次回再挑戦
  }
  g_pendingName.swap(still);
  if (anyHw) g_session.syncHwBreaks();
  return applied;
}

// 引数を「#番号」または式として解釈し、ブレイクの id を fn(id) に渡す（bd/bt 用）。
// #番号 は式評価が不要なのでその場で即 fn を呼ぶ。式は evalAsync 経由で評価し（重い全画像
// 探索でも UI を固めない）、完了後にアドレス→ブレイク id を引いて fn を呼ぶ。
// 失敗時は g_message を設定し fn は呼ばない。
void withBreakId(const std::string& arg, std::function<void(int)> fn) {
  if (!arg.empty() && arg[0] == '#') { fn(atoi(arg.c_str() + 1)); return; }
  evalAsync(arg, [fn](bool ok, uint64_t addr, const std::string& eerr) {
    if (!ok) { g_message = "式エラー: " + eerr; return; }
    const Breakpoint* b = g_session.breaks().userAt(addr);
    if (!b) { g_message = "そのアドレスにブレイクは無い"; return; }
    fn(b->id);
  });
}

// libc++ の std::map / std::set / multimap / multiset（内部は共通の __tree）を in-order に辿り、
// 各ノードの先頭アドレスを返す。treeAddr は __tree オブジェクト先頭:
//   +0x00 __begin_node_（最左ノード）, +0x08 __end_node_（その __left_ が根）, +0x10 size。
// ノード: +0x00 __left_ / +0x08 __right_ / +0x10 __parent_ / +0x18 色 / +0x20 値。
// 走査・列挙に要素の型やサイズは不要（リンク位置が要素型に依らず固定なので）。壊れた木でも
// maxNodes と各ループのガードで必ず止まる。
std::vector<uint64_t> treeNodesLibcxx(uint64_t treeAddr, int maxNodes) {
  std::vector<uint64_t> out;
  auto rd = [](uint64_t a, uint64_t& v) -> bool { return g_session.target().readMemory(a, &v, 8); };
  const uint64_t endNode = treeAddr + 8;            // end() が指す番地（__end_node_）
  uint64_t node = 0;
  if (!rd(treeAddr, node) || node == 0) return out; // 最左（空なら終わり）
  for (int i = 0; i < maxNodes && node && node != endNode; i++) {
    out.push_back(node);
    uint64_t r = 0;
    if (!rd(node + 8, r)) break;
    if (r) {                                         // 右部分木の最左が次
      uint64_t n = r, l = 0; int guard = 0;
      while (rd(n, l) && l && ++guard < 1000000) n = l;
      node = n;
    } else {                                         // 親へ上がり、自分が左 child になる最初の親が次
      uint64_t n = node; int guard = 0;
      while (++guard < 1000000) {
        uint64_t p = 0;
        if (!rd(n + 0x10, p) || p == 0) { n = endNode; break; }
        uint64_t pl = 0; rd(p, pl);
        if (pl == n) { n = p; break; }
        n = p;
      }
      node = n;
    }
  }
  return out;
}

void runCommand(const std::string& line) {
  // 非同期ジョブ（シンボル探索）実行中は次のコマンドを受けない（対象状態を同時に触らない）。
  if (g_jobRunning.load()) { g_message = "処理中です（ESC で中止してください）"; return; }
  g_message.clear();
  g_outputTop = 0; // 新しいコマンド出力は先頭から表示
  g_symsActive = false; g_symsAll.clear(); g_symsHits.clear(); g_symsLineSym.clear(); g_symsSymLine.clear(); g_symsSel = 0; // 直前の :syms 一覧を畳む
  // コマンド実行前のこの境界で、イメージ一覧とユーザ注釈を最新化する。
  //  - refreshImages: dlopen で後から読み込まれたライブラリにも :b / :sym が効くように
  //    （dyld の変更タイムスタンプを見て、変化時だけ再読込するので走行中でも安価）。
  //    停止時は onStoppedEvent でも更新するが、非停止で走行中のまま打たれた場合をここで拾う。
  //  - refreshAnnotations: 外部編集された注釈ファイルを読み直す（条件2）。重い探索を別スレッドへ
  //    投げる前のこの境界で行うので、ワーカが読むイメージ／注釈データは一貫している。
  if (g_session.isAttached()) { g_session.refreshImages(); g_session.refreshAnnotations(); }
  std::string cmd = line, arg;
  size_t sp = line.find(' ');
  if (sp != std::string::npos) { cmd = line.substr(0, sp); arg = line.substr(sp + 1); }

  if (cmd == "q" || cmd == "quit") {
    g_session.detach();
    g_term.leave();
    std::exit(0);
  } else if (cmd == "attach") {
    if (g_session.isAttached()) { g_message = "既に attach 済み（先に :detach）"; return; }
    if (arg.empty()) { openPicker(); return; }   // pid 無し → 一覧から選択
    doAttach((pid_t)parseNum(arg));
  } else if (cmd == "run" || cmd == "launch" || cmd == "runroot" || cmd == "runasroot") {
    if (g_session.isAttached()) { g_message = "既に attach/起動 済み（先に :detach）"; return; }
    bool keepRoot = (cmd == "runroot" || cmd == "runasroot"); // run=降格 / runroot=root 維持
    if (arg.empty()) { g_message = keepRoot ? "使い方: runroot <実行ファイルパス> [引数...]（root のまま起動）"
                                            : "使い方: run <実行ファイルパス> [引数...]"; return; }
    std::vector<std::string> args; { std::string cur; for (char ch : arg) { if (ch==' ') { if(!cur.empty()){args.push_back(cur);cur.clear();} } else cur.push_back(ch); } if(!cur.empty()) args.push_back(cur); }
    g_session.setLaunchKeepRoot(keepRoot); // 以後の :restart もこの選択を踏襲する
    doLaunch(args);
  } else if (cmd == "restart" || cmd == "rerun") {
    doRestart(); // 対象を終了して同じ引数・同じアドレスで起動し直し、ブレイクを張り直す
  } else if (cmd == "detach") {
    g_session.detach();
    g_state = UiState::Idle;
    g_message = "detached";
  } else if (cmd == "auto") {
    if (g_state != UiState::Stopped) { g_message = "auto は停止中のみ（まずブレイク等で停止してから）"; return; }
    std::vector<std::string> toks; { std::string cur; for (char ch : arg) { if (ch==' ') { if(!cur.empty()){toks.push_back(cur);cur.clear();} } else cur.push_back(ch); } if(!cur.empty()) toks.push_back(cur); }
    int mask = 0;
    if (toks.empty()) mask = 1 | 2 | 4;             // 既定: call/syscall/ret すべて
    else for (auto& t : toks) {
      if (t == "call") mask |= 1;
      else if (t == "syscall" || t == "sc") mask |= 2;
      else if (t == "ret") mask |= 4;
      else if (t == "all") mask |= 7;
      else { g_message = "指定は call / syscall(sc) / ret / all（省略で all）"; return; }
    }
    g_autoMask = mask; g_autoSteps = 0;
    g_session.stepInto(); g_state = UiState::Running; // 以降は Stopped ハンドラが自動継続
    g_message = "auto 実行中…（Ctrl+C で中断）";
  } else if (cmd == "b") {
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    evalAsync(arg, [arg](bool ok, uint64_t addr, const std::string& eerr) {
      g_jobBpOutcome = 0; // 設置できたら 1 に上げる（途中で return＝未設置なので c 予約は再開しない）
      if (!ok) {
        if (isUnresolvedSymError(eerr)) { // 未ロードのライブラリのシンボル → 予約（dlopen 後に自動設定）
          int pid = reserveNameBp(arg, 0, 0, false, false, false);
          g_message = "予約 P" + std::to_string(pid) + ": " + trimStr(arg) + " は未ロード。ロードされ次第ソフトブレイクを張ります（bl で確認 / bd P" + std::to_string(pid) + " で取消）";
        } else g_message = "式エラー: " + eerr;
        return;
      }
      // 非同期シンボル解決の完了は JobDone で後から走る。その間に対象が終了（TargetExited→detach で
      // arch を破棄）していることがあるので、ここで再確認してから対象へ触る（さもないと null arch 参照）。
      if (!g_session.isAttached()) { g_message = "対象が終了したためブレイクを設定できません"; return; }
      const Breakpoint* bp = g_session.breaks().add(addr);
      if (bp) {
        g_jobBpOutcome = 1;
        std::string w = g_session.describe(addr);
        char buf[96]; snprintf(buf, sizeof(buf), "#%d ブレイク設定 0x%llx", bp->id, (unsigned long long)addr);
        g_message = std::string(buf) + (w.empty() ? "" : ("  " + w));
      } else {
        g_message = "ブレイク設定失敗（メモリに書けない？）";
      }
    });
  } else if (cmd == "bh") {
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    evalAsync(arg, [arg](bool ok, uint64_t addr, const std::string& eerr) {
      g_jobBpOutcome = 0; // 設置できたら 1 に上げる
      if (!ok) {
        if (isUnresolvedSymError(eerr)) { // 未ロードのライブラリのシンボル → 予約（dlopen 後に HW ブレイク）
          int pid = reserveNameBp(arg, 1, 0, false, false, false);
          g_message = "予約 P" + std::to_string(pid) + ": " + trimStr(arg) + " は未ロード。ロードされ次第 HW ブレイクを張ります（bl で確認 / bd P" + std::to_string(pid) + " で取消）";
        } else g_message = "式エラー: " + eerr;
        return;
      }
      if (!g_session.isAttached()) { g_message = "対象が終了したため HW ブレイクを設定できません"; return; }
      const Breakpoint* bp = g_session.breaks().addHw(addr);
      if (bp) {
        g_jobBpOutcome = 1;
        g_session.syncHwBreaks(); // デバッグレジスタへ反映
        std::string w = g_session.describe(addr);
        char buf[96]; snprintf(buf, sizeof(buf), "#%d HW ブレイク設定 0x%llx", bp->id, (unsigned long long)addr);
        g_message = std::string(buf) + (w.empty() ? "" : ("  " + w));
      } else {
        char buf[80]; snprintf(buf, sizeof(buf), "HW ブレイク空きなし（最大 %d 本）", g_session.breaks().hwCapacity());
        g_message = buf;
      }
    });
  } else if (cmd == "tb" || cmd == "tbh") {
    // 一度きり（one-shot）ブレイク: 命中して停止を見せたら自動削除する。tb=ソフト / tbh=HW。
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    bool hw = (cmd == "tbh");
    evalAsync(arg, [arg, hw](bool ok, uint64_t addr, const std::string& eerr) {
      g_jobBpOutcome = 0; // 設置できたら 1 に上げる
      if (!ok) {
        if (isUnresolvedSymError(eerr)) { // 未ロード → 一度きりで予約
          int pid = reserveNameBp(arg, hw ? 1 : 0, 0, false, false, true);
          g_message = "予約 P" + std::to_string(pid) + ": " + trimStr(arg) + " は未ロード。ロードされ次第" + (hw ? " HW " : "ソフト") + "一度きりブレイクを張ります（bd P" + std::to_string(pid) + " で取消）";
        } else g_message = "式エラー: " + eerr;
        return;
      }
      if (!g_session.isAttached()) { g_message = "対象が終了したためブレイクを設定できません"; return; }
      const Breakpoint* bp = hw ? g_session.breaks().addHw(addr, true) : g_session.breaks().add(addr, true);
      if (bp) {
        g_jobBpOutcome = 1;
        if (hw) g_session.syncHwBreaks();
        std::string w = g_session.describe(addr);
        char buf[96]; snprintf(buf, sizeof(buf), "#%d %s一度きりブレイク設定 0x%llx", bp->id, hw ? "HW " : "", (unsigned long long)addr);
        g_message = std::string(buf) + (w.empty() ? "" : ("  " + w));
      } else {
        g_message = hw ? "HW ブレイク空きなし" : "ブレイク設定失敗（メモリに書けない？）";
      }
    });
  } else if (cmd == "w") {
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    if (arg.empty()) { g_message = "使い方: w <式> [サイズ 1/2/4/8] [r|w|rw]（既定 8 書込）"; return; }
    // 空白区切り: 先頭=式、残り=サイズ/種別（順不同）
    std::vector<std::string> toks; { std::string cur; for (char ch : arg) { if (ch==' ') { if(!cur.empty()){toks.push_back(cur);cur.clear();} } else cur.push_back(ch); } if(!cur.empty()) toks.push_back(cur); }
    std::string expr = toks[0]; int size = 8; bool onR = false, onW = false;
    for (size_t i = 1; i < toks.size(); i++) {
      const std::string& t = toks[i];
      if (t=="1"||t=="2"||t=="4"||t=="8") size = atoi(t.c_str());
      else if (t=="r"||t=="w"||t=="rw"||t=="wr") { onR = t.find('r')!=std::string::npos; onW = t.find('w')!=std::string::npos; }
      else { g_message = "不明な指定: " + t + "（サイズは 1/2/4/8、種別は r/w/rw）"; return; }
    }
    if (!onR && !onW) onW = true; // 既定は書込監視
    evalAsync(expr, [expr, size, onR, onW](bool ok, uint64_t addr, const std::string& eerr) {
      g_jobBpOutcome = 0; // 設置できたら 1 に上げる
      if (!ok) {
        if (isUnresolvedSymError(eerr)) { // 未ロードのライブラリのシンボル → 予約（dlopen 後にウォッチ）
          int pid = reserveNameBp(expr, 2, size, onR, onW, false);
          g_message = "予約 P" + std::to_string(pid) + ": " + trimStr(expr) + " は未ロード。ロードされ次第ウォッチを張ります（bl で確認 / bd P" + std::to_string(pid) + " で取消）";
        } else g_message = "式エラー: " + eerr;
        return;
      }
      if (!g_session.isAttached()) { g_message = "対象が終了したためウォッチを設定できません"; return; }
      if (addr % (uint64_t)size != 0) { char m[96]; snprintf(m, sizeof(m), "アドレス 0x%llx は %d バイト境界に未整列", (unsigned long long)addr, size); g_message = m; return; }
      const Breakpoint* wp = g_session.breaks().addWatch(addr, size, onR, onW);
      if (wp) {
        g_jobBpOutcome = 1;
        g_session.syncHwBreaks();
        const char* mode = (onR&&onW) ? "R/W" : onR ? "R" : "W";
        std::string nm = g_session.describe(addr);
        char m[160]; snprintf(m, sizeof(m), "#%d ウォッチ設定 0x%llx %dバイト %s", wp->id, (unsigned long long)addr, size, mode);
        g_message = std::string(m) + (nm.empty() ? "" : ("  " + nm));
      } else {
        char m[80]; snprintf(m, sizeof(m), "ウォッチ空きなし（最大 %d 本）", g_session.breaks().watchCapacity());
        g_message = m;
      }
    });
  } else if (cmd == "bl") {
    const auto& bl = g_session.breaks().list();
    if (bl.empty() && g_pendingName.empty()) { g_message = "ブレイクポイントなし（:b <式> で設定）"; return; }
    std::string s;
    for (const auto& b : bl) {
      char head[96]; snprintf(head, sizeof(head), "#%d 0x%llx", b.id, (unsigned long long)b.addr);
      std::string one = head;
      std::string w = g_session.symbolName(b.addr);
      if (!w.empty()) one += " " + w;
      if (b.watch) { char t[32]; snprintf(t, sizeof(t), " [W %s%dB]", (b.onRead&&b.onWrite)?"rw":b.onRead?"r":"w", b.watchSize); one += t; }
      else if (b.hw) one += " [HW]";
      if (b.oneshot) one += " [1回]";
      if (!b.enabled) one += " [無効]";
      if (b.hits) { char h[24]; snprintf(h, sizeof(h), " (%lluhit)", (unsigned long long)b.hits); one += h; }
      if (!s.empty()) s += "   ";
      s += one;
    }
    // 名前で予約中（未ロードのライブラリのシンボル。dlopen 後に自動設定）
    for (const auto& p : g_pendingName) {
      const char* k = p.kind == 2 ? "W" : p.kind == 1 ? "HW" : "soft";
      std::string one = "P" + std::to_string(p.pid) + " 予約 " + p.expr + " [" + k + "] (未ロード)";
      if (!s.empty()) s += "   ";
      s += one;
    }
    g_message = s;
  } else if (cmd == "be" || cmd == "bedit") {
    openBpEditor(); // 対話編集オーバレイ（一覧＋選択して削除/有効無効/Soft⇄Hard/条件編集）
  } else if (cmd == "bd") {
    if (arg.empty()) { g_message = "使い方: bd <#番号 | P予約番号 | 式>"; return; }
    std::string a = trimStr(arg);
    if ((a[0] == 'P' || a[0] == 'p') && a.size() > 1 && isdigit((unsigned char)a[1])) { // P<n>: 名前予約の取消
      int pid = atoi(a.c_str() + 1);
      size_t before = g_pendingName.size();
      g_pendingName.erase(std::remove_if(g_pendingName.begin(), g_pendingName.end(),
                          [pid](const PendingNameBp& p) { return p.pid == pid; }), g_pendingName.end());
      g_message = (g_pendingName.size() < before) ? ("予約 P" + std::to_string(pid) + " を取消") : "その予約番号は無い";
      return;
    }
    withBreakId(arg, [](int id) { // #番号 は即時、式は非同期評価のあと
      if (g_session.breaks().removeId(id)) { g_session.syncHwBreaks(); char m[32]; snprintf(m, sizeof(m), "#%d を削除", id); g_message = m; }
      else g_message = "そのブレイクは無い";
    });
  } else if (cmd == "bt") {
    if (arg.empty()) { g_message = "使い方: bt <#番号 | 式>（指定したブレイクの有効⇄無効を切替）"; return; }
    withBreakId(arg, [](int id) { // #番号 は即時、式は非同期評価のあと
      const Breakpoint* b = g_session.breaks().byId(id);
      if (!b) { g_message = "そのブレイクは無い"; return; }
      bool want = !b->enabled;
      if (g_session.breaks().setEnabled(id, want)) { g_session.syncHwBreaks(); char m[48]; snprintf(m, sizeof(m), "#%d を%s", id, want ? "有効化" : "無効化"); g_message = m; }
      else g_message = "切替に失敗";
    });
  } else if (cmd == "sym") {
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    evalAsync(arg, [](bool ok, uint64_t addr, const std::string& eerr) {
      if (!ok) { g_message = "式エラー: " + eerr; return; }
      std::string w = g_session.describe(addr);
      g_message = fmtAddr(addr) + (w.empty() ? "  (どのイメージにも入っていない)" : ("  " + w));
    });
  } else if (cmd == "what" || cmd == "whatis" || cmd == "w?") {
    // アドレスの「正体」を推定: コード/データ/定数/スタック/ヒープ/vtable/関数ポインタ など。
    // 停止中にメモリ・スレッドを調べるので停止必須。式は evalAsync（中止可）で解決する。
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    if (g_state != UiState::Stopped) { g_message = "what は停止中のみ（メモリ/スレッドを調べます）"; return; }
    if (trimStr(arg).empty()) { g_message = "使い方: what <式>   （例: what $pc / what &gvar / what 0x...）"; return; }
    evalAsync(arg, [](bool ok, uint64_t addr, const std::string& eerr) {
      if (!ok) { g_message = "式エラー: " + eerr; return; }
      if (g_state != UiState::Stopped) { g_message = "what は停止中のみ"; return; } // 評価中に状態が変わった場合
      auto lines = g_session.whatIs(addr);
      if (lines.empty()) { g_message = "正体を判定できませんでした"; return; }
      g_outputTitle = lines.front();
      g_output.assign(lines.begin() + 1, lines.end());
    });
  } else if (cmd == "fnsize" || cmd == "funcsize" || cmd == "fsize") {
    // 関数サイズ（バイト数）の推定。式省略時は選択カーソル／現在 PC の関数。
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    if (g_state != UiState::Stopped) { g_message = "fnsize は停止中のみ（メモリを調べます）"; return; }
    auto show = [](uint64_t addr) {
      FuncExtent e = g_session.estimateFuncSize(addr);
      if (!e.ok) { g_message = "関数サイズを推定できません: " + e.note; return; }
      char who[96];
      if (!e.name.empty()) snprintf(who, sizeof(who), "%s!%s", e.image.c_str(), e.name.c_str());
      else                 snprintf(who, sizeof(who), "%s 0x%llx", e.image.c_str(), (unsigned long long)e.start);
      char t[192];
      snprintf(t, sizeof(t), "関数サイズ推定: %s = %llu バイト (0x%llx)",
               who, (unsigned long long)e.size, (unsigned long long)e.size);
      g_outputTitle = t;
      g_output.clear();
      char l[160];
      snprintf(l, sizeof(l), "  範囲: 0x%llx .. 0x%llx", (unsigned long long)e.start, (unsigned long long)e.end);
      g_output.push_back(l);
      if (e.rawEnd > e.end) { // 末尾パディングを除外した分、次関数境界までの span も併記
        uint64_t span = e.rawEnd - e.start, pad = e.rawEnd - e.end;
        char r2[160];
        snprintf(r2, sizeof(r2), "  次境界まで: %llu バイト (0x%llx)  （末尾パディング %llu バイト込み）",
                 (unsigned long long)span, (unsigned long long)span, (unsigned long long)pad);
        g_output.push_back(r2);
      }
      g_output.push_back("  根拠: " + e.method);
      if (!e.note.empty()) g_output.push_back("  注意: " + e.note);
    };
    std::string a = trimStr(arg);
    if (a.empty()) { show(g_curAddr ? g_curAddr : g_session.stopPc()); }
    else evalAsync(a, [show](bool ok, uint64_t addr, const std::string& eerr) {
      if (!ok) { g_message = "式エラー: " + eerr; return; }
      if (g_state != UiState::Stopped) { g_message = "fnsize は停止中のみ"; return; }
      show(addr);
    });
  } else if (cmd == "dis" || cmd == "disas" || cmd == "disassemble") {
    // 逆アセンブル画面（ペイン）を移動する。dis <式> でそのアドレスから、dis で現在 PC へ。
    // オーバレイ（ページャ）ではなく本体の逆アセンブル表示を動かす。以降 ↑↓/Ctrl+F で移動可。
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    if (g_state != UiState::Stopped) { g_message = "dis は停止中のみ（逆アセンブル画面の移動）"; return; }
    std::string a = trimStr(arg);
    if (a.empty()) {
      g_disasmFollow = true; g_disasmTrail.clear(); g_curAddr = 0; // 現在 PC へ戻す（追従）
      g_message = "逆アセンブル: 現在位置(PC)へ";
    } else {
      evalAsync(a, [](bool ok, uint64_t addr, const std::string& eerr) {
        if (!ok) { g_message = "式エラー: " + eerr; return; }
        if (g_state != UiState::Stopped) { g_message = "dis は停止中のみ（逆アセンブル画面の移動）"; return; } // 評価中に状態が変わった場合
        g_disasmTop = addr; g_disasmFollow = false; g_disasmTrail.clear(); g_curAddr = addr; g_focus = Focus::Disasm;
        std::string w = g_session.describe(addr);
        g_message = "逆アセンブル: " + (w.empty() ? "0x" : w) + " から（↑↓/Ctrl+F で移動、s/n/c で現在位置へ）";
      });
    }
  } else if (cmd == "reg") {
    if (g_state != UiState::Stopped) { g_message = "レジスタは停止中のみ参照／変更できます"; return; }
    const void* ts = g_session.stopState().data();
    size_t eq = arg.find('=');
    if (eq != std::string::npos) { // 書き込み  reg <名前>=<式>
      auto trim = [](std::string s) { size_t a = s.find_first_not_of(' '); if (a == std::string::npos) return std::string(); size_t b = s.find_last_not_of(' '); return s.substr(a, b - a + 1); };
      std::string name = trim(arg.substr(0, eq)), vexpr = trim(arg.substr(eq + 1));
      if (name.empty() || vexpr.empty()) { g_message = "使い方: reg <名前>=<式>"; return; }
      evalAsync(vexpr, [name](bool ok, uint64_t val, const std::string& eerr) {
        if (!ok) { g_message = "式エラー: " + eerr; return; }
        if (g_state != UiState::Stopped) { g_message = "レジスタは停止中のみ参照／変更できます"; return; } // 評価中に状態が変わった場合
        if (g_session.setRegister(name, val)) { char m[80]; snprintf(m, sizeof(m), "%s = 0x%llx に設定", name.c_str(), (unsigned long long)val); g_message = m; }
        else g_message = "書き込めないレジスタ: " + name;
      });
      return;
    }
    // ベクタ/浮動小数レジスタ（xmmN / vN、または xmm/v で全部）。128bit なので別経路で表示。
    {
      std::string a = arg; if (!a.empty() && (a[0]=='$'||a[0]=='%')) a = a.substr(1);
      bool wantAll = (a=="xmm" || a=="v" || a=="vec" || a=="fp" || a=="fpregs");
      bool wantOne = (a.rfind("xmm",0)==0 && a.size()>3) || (a.size()>=2 && a[0]=='v' && std::isdigit((unsigned char)a[1]));
      if (wantAll || wantOne) {
        std::vector<uint8_t> fs;
        if (!g_session.target().getFloatState(g_session.stopThread(), fs)) { g_message = "ベクタレジスタを取得できない"; return; }
        auto vregs = g_session.arch().vectorRegisters(fs.data());
        if (vregs.empty()) { g_message = "このアーキはベクタレジスタ未対応"; return; }
        g_output.clear(); g_outputTitle = "ベクタレジスタ";
        for (auto& vr : vregs) {
          if (wantOne && vr.name != a) continue;
          std::string hex = "0x"; char hx[3];
          for (int k = 15; k >= 0; k--) { snprintf(hx, sizeof(hx), "%02x", vr.bytes[k]); hex += hx; } // 上位→下位で読める向きに
          char b[96]; snprintf(b, sizeof(b), "%-6s = %s", vr.name.c_str(), hex.c_str());
          g_output.push_back(b);
          // float/double としての解釈も併記（bytes は下位→上位＝リトルエンディアンそのまま）。
          if (vr.bytes.size() >= 16) {
            double d[2]; float f[4];
            std::memcpy(d, vr.bytes.data(), 16);
            std::memcpy(f, vr.bytes.data(), 16);
            char fb[200];
            snprintf(fb, sizeof(fb),
                     "         f64=[%.17g, %.17g]  f32=[%.9g, %.9g, %.9g, %.9g]",
                     d[0], d[1], (double)f[0], (double)f[1], (double)f[2], (double)f[3]);
            g_output.push_back(fb);
          }
        }
        if (g_output.empty()) { g_message = "不明なベクタレジスタ: " + a; g_outputTitle.clear(); }
        return;
      }
    }
    if (!arg.empty()) { // 1 レジスタ参照
      uint64_t v = 0;
      if (g_session.arch().readRegisterByName(ts, arg, v)) {
        char m[80]; snprintf(m, sizeof(m), "%s = 0x%llx (%lld)", arg.c_str(), (unsigned long long)v, (long long)v);
        g_message = m;
      } else g_message = "不明なレジスタ: " + arg;
      return;
    }
    auto regs = g_session.arch().registers(ts);
    g_output.clear(); g_outputTitle = "レジスタ";
    for (auto& r : regs) {
      char b[96]; snprintf(b, sizeof(b), "%-6s = 0x%016llx  (%lld)", r.name.c_str(), (unsigned long long)r.value, (long long)r.value);
      g_output.push_back(b);
    }
  } else if (cmd == "call") {
    // 対象内で関数を呼ぶ（lldb/gdb の call 相当）。構文: call <func>(<arg>, …)
    // func と各引数は式（数値・$reg・module!sym 等）。整数/ポインタのみ・レジスタ渡し本数まで（第1弾）。
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    if (g_state != UiState::Stopped) { g_message = "call は停止中のみ（まずブレイク等で停止してから）"; return; }
    std::string expr = trimStr(arg);
    size_t lp = expr.find('(');
    if (lp == std::string::npos || expr.empty() || expr.back() != ')') {
      g_message = "使い方: call <func>(<arg>, …)   例: call malloc(0x20)  /  call foo(1, $rdi)"; return;
    }
    std::string calleeExpr = trimStr(expr.substr(0, lp));
    std::string inner = expr.substr(lp + 1, expr.size() - lp - 2); // '(' の次〜最後の ')' の手前
    if (calleeExpr.empty()) { g_message = "呼び出す関数が空です"; return; }
    // 引数をトップレベルのカンマで分割（ネストした括弧は無視する）。
    std::vector<std::string> argExprs;
    { std::string cur; int depth = 0;
      for (char ch : inner) {
        if (ch == '(') { depth++; cur.push_back(ch); }
        else if (ch == ')') { depth--; cur.push_back(ch); }
        else if (ch == ',' && depth == 0) { argExprs.push_back(trimStr(cur)); cur.clear(); }
        else cur.push_back(ch);
      }
      std::string last = trimStr(cur);
      if (!last.empty() || !argExprs.empty()) { if (!last.empty()) argExprs.push_back(last); }
    }
    // func と各引数を評価。
    Expression ex(g_session); ex.setRegState(viewRegSnapshot());
    uint64_t callee = 0; std::string eerr;
    if (!ex.eval(calleeExpr, callee, eerr)) { g_message = "関数アドレスの式エラー: " + eerr; return; }
    std::vector<uint64_t> argv; argv.reserve(argExprs.size());
    for (size_t i = 0; i < argExprs.size(); i++) {
      uint64_t v = 0; Expression ea(g_session); ea.setRegState(viewRegSnapshot());
      if (!ea.eval(argExprs[i], v, eerr)) { char p[32]; snprintf(p, sizeof(p), "第%zu引数", i + 1); g_message = std::string(p) + "の式エラー: " + eerr; return; }
      argv.push_back(v);
    }
    // 表示用ラベル "foo(0x1, 0x2)"。
    std::string label = calleeExpr + "(";
    for (size_t i = 0; i < argv.size(); i++) { if (i) label += ", "; char b[32]; snprintf(b, sizeof(b), "0x%llx", (unsigned long long)argv[i]); label += b; }
    label += ")";
    // 実行（同期ブロッキング。対象内で callee が走り、戻り番地トラップで戻る）。
    Session::CallOutcome oc; std::string cerr;
    if (!g_session.callFunction(callee, argv, oc, cerr)) { g_message = "call 失敗: " + cerr; return; }
    char m[160];
    if (oc.returned)
      snprintf(m, sizeof(m), "%s = 0x%llx (%lld)", label.c_str(), (unsigned long long)oc.returnValue, (long long)oc.returnValue);
    else
      snprintf(m, sizeof(m), "呼び出しが中断されました（%s、0x%llx で停止）。状態は呼び出し前へ復元しました", label.c_str(), (unsigned long long)oc.stopPc);
    g_message = m;
  } else if (cmd == "x" || cmd.rfind("x/", 0) == 0) {
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    // 書式指定は "x/4xg 式" でも "x /4xg 式" でも可。無指定なら従来の 16 進ダンプ。
    std::string spec; if (cmd.size() > 2) spec = cmd.substr(2); // "x/..." 形式
    std::vector<std::string> toks; { std::string cur; for (char ch : arg) { if (ch==' ') { if(!cur.empty()){toks.push_back(cur);cur.clear();} } else cur.push_back(ch); } if(!cur.empty()) toks.push_back(cur); }
    if (spec.empty() && !toks.empty() && !toks[0].empty() && toks[0][0] == '/') { spec = toks[0].substr(1); toks.erase(toks.begin()); }
    // 式が無ければ「前回の続き」。書式だけ変えて続けることもできる（例: x/i → x）。
    if (toks.empty()) {
      if (!g_xHasLast) { g_message = "使い方: x <式> [バイト数]  /  x/<個数><書式><サイズ> <式>（続きは引数なし x か Enter）"; return; }
      if (!spec.empty()) g_xSpec = spec; // 続きで書式変更
      xContinue();
      return;
    }
    evalAsync(toks[0], [spec, toks](bool ok, uint64_t addr, const std::string& eerr) {
      if (!ok) { g_message = "式エラー: " + eerr; return; }
      g_xSpec = spec;
      if (spec.empty()) { // 従来の 16 進ダンプ（バイト数指定可。無指定は画面いっぱい＝defaultDumpBytes）
        g_xClassicBytes = (toks.size() > 1) ? (int)parseNum(toks[1]) : defaultDumpBytes();
        classicDump(addr, g_xClassicBytes);
      } else {
        examineMemory(spec, addr);
      }
      if (!g_output.empty()) { g_xHasLast = true; g_xActive = true; }
    });
  } else if (cmd == "img" || cmd == "libs") {
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    g_session.refreshImages();
    const auto& imgs = g_session.images().images();
    g_output.clear(); g_outputTitle = "イメージ " + std::to_string(imgs.size()) + " 個（:syms <名前> でシンボル一覧）";
    for (const auto& im : imgs) {
      char b[320]; snprintf(b, sizeof(b), "0x%012llx  +0x%08llx  %s", (unsigned long long)im.loadAddr, (unsigned long long)im.textSize, im.name.c_str());
      g_output.push_back(b);
    }
  } else if (cmd == "syms") {
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    g_session.refreshImages();
    // 第1語=ライブラリ名（省略で既定ライブラリ）、残り=絞り込み（部分一致・大小無視）
    std::vector<std::string> toks; { std::string cur; for (char ch : arg) { if (ch==' ') { if(!cur.empty()){toks.push_back(cur);cur.clear();} } else cur.push_back(ch); } if(!cur.empty()) toks.push_back(cur); }
    const Image* im = nullptr; std::string filt;
    if (toks.empty()) im = g_session.defaultLibImage();
    else { im = g_session.images().byName(toks[0]); for (size_t i = 1; i < toks.size(); i++) filt += (i>1?" ":"") + toks[i]; }
    if (!im) { g_message = toks.empty() ? "対象ライブラリが不明" : ("ライブラリが見つからない: " + toks[0]); return; }
    const auto& syms = g_session.symbols().forImage(*im);
    // 独自定義シンボル（ユーザ注釈）も一緒に出す。元からあるシンボルと混ぜて並べ、印（*）で区別する。
    g_session.annotations().refresh(*im); // 外部編集を取り込んでから一覧化
    auto annList = g_session.annotations().list(*im);
    if (g_interactive) {
      // 対話(TUI): 全シンボルを一度だけ取り出して（表示名のデマングル込み・照合用に小文字化）キャッシュし、
      // 曖昧フィルタ＋並び替えオーバレイを開く。以降の打鍵・Tab は symsRebuild だけで固まらない。
      g_symsAll.clear(); g_symsAll.reserve(syms.size() + annList.size());
      auto lower = [](std::string v){ std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c){ return (char)std::tolower(c); }); return v; };
      for (const auto& s : syms) {
        const std::string& dn = g_session.symbols().displayName(s); // 遅延デマングル（このイメージぶん）
        g_symsAll.push_back(SymEntry{ s.addr, dn, lower(dn), lower(s.mangled), false });
      }
      for (const auto& a : annList) {               // 独自定義（名前付き注釈のみ）
        if (a.name.empty()) continue;
        std::string ln = lower(a.name);
        g_symsAll.push_back(SymEntry{ a.unslid + im->slide, a.name, ln, ln, true });
      }
      g_symsImgName = im->name; g_symsFilter = filt; g_symsSort = 0; g_symsShowCustom = true; g_symsActive = true;
      g_symsSel = 0; g_outputTop = 0;
      symsRebuild();
    } else {
      // バッチ(非対話): 一括出力（部分一致・大小無視・アドレス順・1 行＝出力安定）。印の桁で独自定義(*)を区別。
      std::string lf = filt; std::transform(lf.begin(), lf.end(), lf.begin(), [](unsigned char c){ return (char)std::tolower(c); });
      struct Row { uint64_t addr; std::string name; bool custom; };
      std::vector<Row> rows;
      for (const auto& s : syms) {
        const std::string& dn = g_session.symbols().displayName(s); // 遅延デマングル（この一覧ぶんだけ）
        if (!lf.empty()) {
          std::string hay = dn + " " + s.mangled;
          std::transform(hay.begin(), hay.end(), hay.begin(), [](unsigned char c){ return (char)std::tolower(c); });
          if (hay.find(lf) == std::string::npos) continue;
        }
        rows.push_back(Row{ s.addr, dn, false });
      }
      size_t customShown = 0;
      for (const auto& a : annList) {
        if (a.name.empty()) continue;
        if (!lf.empty()) { std::string h = a.name; std::transform(h.begin(),h.end(),h.begin(),[](unsigned char c){return (char)std::tolower(c);}); if (h.find(lf)==std::string::npos) continue; }
        rows.push_back(Row{ a.unslid + im->slide, a.name, true }); customShown++;
      }
      std::stable_sort(rows.begin(), rows.end(), [](const Row& x, const Row& y){ return x.addr < y.addr; }); // アドレス順
      g_output.clear();
      for (const auto& r : rows) { char b[384]; snprintf(b, sizeof(b), "0x%012llx %c %s", (unsigned long long)r.addr, r.custom?'*':' ', r.name.c_str()); g_output.push_back(b); }
      g_outputTitle = im->name + " のシンボル " + std::to_string(rows.size()) + " 個"
                    + (customShown ? ("（* 独自定義 " + std::to_string(customShown) + " 個）") : "")
                    + (filt.empty() ? "" : ("（絞込: " + filt + "）"));
      if (g_output.empty()) g_output.push_back(filt.empty() ? "(シンボルなし)" : "(一致なし)");
    }
  } else if (cmd == "struct" || cmd == "pt") {
    // :struct <型名>,<式>  指定アドレスのメモリを DWARF の型として展開して表示（-g/dSYM が要る）。
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    auto parts = splitComma(arg, 2);
    if (parts.size() < 2) { g_message = "使い方: struct <型名>,<式>（例: struct Point,$rsp / :types で型名一覧）"; return; }
    std::string tname = trimStr(parts[0]);
    // "struct Foo" / "union Foo" / "enum Foo" の接頭辞は外す（DWARF は素の名前で持つ）
    for (const char* pre : {"struct ", "union ", "enum ", "class "}) {
      size_t n = strlen(pre); if (tname.rfind(pre, 0) == 0) { tname = trimStr(tname.substr(n)); break; }
    }
    if (tname.empty()) { g_message = "型名が空です"; return; }
    std::string expr = trimStr(parts[1]);
    evalAsync(expr, [tname](bool ok, uint64_t addr, const std::string& eerr) {
      if (!ok) { g_message = "式エラー: " + eerr; return; }
      const DwarfTypes* tt = nullptr;
      const DwType* root = g_session.findType(tname, tt, addr, viewPc());
      if (!root || !tt) { g_message = "型が見つからない: " + tname + "（-g/dSYM 付きビルド？ :types で一覧）"; return; }
      uint64_t sz = dwSizeOf(tt, root);
      if (sz == 0) sz = 8;
      if (sz > (1u << 16)) sz = (1u << 16); // 読みすぎ防止（64KB 上限）
      std::vector<uint8_t> buf((size_t)sz, 0); std::vector<char> okr;
      readMemoryTolerant(addr, buf.data(), okr, (size_t)sz);
      g_output.clear();
      char th[224]; snprintf(th, sizeof(th), "型 %s @ 0x%llx （%llu バイト）",
                             dwTypeName(tt, root).c_str(), (unsigned long long)addr, (unsigned long long)sz);
      g_outputTitle = th;
      dwEmit(g_output, tt, root, buf.data(), okr, 0, addr, dwTypeName(tt, root), 0, 0);
      if (g_output.empty()) g_output.push_back("(表示するものがありません)");
      g_outputTop = 0;
    });
  } else if (cmd == "types") {
    // :types [絞込]  既定ライブラリ（無ければ主実行ファイル）の DWARF 型名を一覧（構造体/共用体/enum/typedef）。
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    const Image* im = g_session.defaultLibImage();
    if (!im) im = g_session.images().mainExecutable();
    auto names = g_session.typeNames(im, trimStr(arg));
    g_output.clear();
    for (const auto& n : names) { if (n.rfind("__", 0) == 0) continue; g_output.push_back(n); } // __ 始まりの内部型は除く
    g_outputTitle = (im ? im->name : std::string("?")) + " の型 " + std::to_string(g_output.size()) + " 個"
                  + (trimStr(arg).empty() ? "" : ("（絞込: " + trimStr(arg) + "）")) + "  — :struct <型名>,<式> で展開";
    if (g_output.empty()) g_output.push_back(trimStr(arg).empty() ? "(型情報なし。-g/dSYM 付きでビルド？)" : "(一致なし)");
    g_outputTop = 0;
  } else if (cmd == "map" || cmd.rfind("map/", 0) == 0) {
    // libc++ の std::map / std::set（__tree）を辿って各要素を表示する。TUI・バッチ共通。
    //   map[/書式] <tree式> [値オフセット=0x20] [件数]
    // 走査に型情報は不要（ノードのリンク位置が固定）。値は examine と同じ書式（既定 /4xg）で、
    // 各ノード+値オフセットから表示する。std::map の mapped 値なら値オフセットに 0x38 等を渡す。
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    std::string spec; if (cmd.size() > 4) spec = cmd.substr(4);     // "map/..." 形式の書式部
    std::vector<std::string> toks; { std::string cur; for (char ch : arg) { if (ch==' ') { if(!cur.empty()){toks.push_back(cur);cur.clear();} } else cur.push_back(ch); } if(!cur.empty()) toks.push_back(cur); }
    if (spec.empty() && !toks.empty() && !toks[0].empty() && toks[0][0] == '/') { spec = toks[0].substr(1); toks.erase(toks.begin()); }
    if (toks.empty()) { g_message = "使い方: map[/書式] <tree式> [値オフセット=0x20] [件数|-] [ポインタ先バイト数]（例: map/8xg $rdi+0x210 0x38 - 64）"; return; }
    std::string treeExpr = toks[0];
    uint64_t valoff = (toks.size() > 1) ? parseNum(toks[1]) : 0x20;
    long wantNodes = -1;                                               // 件数（- / * は自動＝size ぶん）
    if (toks.size() > 2 && toks[2] != "-" && toks[2] != "*") wantNodes = (long)parseNum(toks[2]);
    long derefBytes = (toks.size() > 3) ? (long)parseNum(toks[3]) : 0; // 値が読めるアドレス(ポインタ)なら、その先をこのバイト数ぶん入れ子ダンプ（0=無効。vsize=8 のときのみ）
    if (derefBytes < 0) derefBytes = 0; if (derefBytes > 4096) derefBytes = 4096;
    evalAsync(treeExpr, [spec, valoff, wantNodes, derefBytes](bool ok, uint64_t treeAddr, const std::string& eerr) {
      if (!ok) { g_message = "式エラー: " + eerr; return; }
      // 値表示の書式（examine と同じ解釈。既定 4xg）
      int vcount = 0; char vfmt = 'x'; int vsize = 0;
      { size_t i = 0; while (i < spec.size() && spec[i]>='0' && spec[i]<='9') { vcount=vcount*10+(spec[i]-'0'); i++; }
        for (; i < spec.size(); i++) { char c=spec[i];
          if (c=='b')vsize=1; else if(c=='h')vsize=2; else if(c=='w')vsize=4; else if(c=='g')vsize=8;
          else if(c=='x'||c=='d'||c=='u'||c=='o'||c=='t'||c=='c'||c=='f'||c=='a'||c=='s')vfmt=c; }
        if (vcount<=0) vcount = (vfmt=='s')?1:4; if (vsize<=0) vsize=8; if (vfmt=='c') vsize=1; }
      uint64_t sz = 0; g_session.target().readMemory(treeAddr + 0x10, &sz, 8); // __tree の size フィールド
      const int cap = 512;                                                     // 暴走防止の上限
      int maxN = (wantNodes >= 0) ? (int)wantNodes : ((sz > 0 && sz <= (uint64_t)cap) ? (int)sz : cap);
      if (maxN > cap) maxN = cap; if (maxN < 0) maxN = 0;
      auto nodes = treeNodesLibcxx(treeAddr, maxN);
      g_output.clear();
      bool mism = (wantNodes < 0 && sz > 0 && (uint64_t)nodes.size() != sz);
      char th[224];
      snprintf(th, sizeof(th), "map 0x%llx  size=%llu  走査 %zu 件%s",
               (unsigned long long)treeAddr, (unsigned long long)sz, nodes.size(),
               mism ? "  ⚠ size と不一致（別 ABI / 破損 / 上限）" : "");
      g_outputTitle = th;
      for (size_t i = 0; i < nodes.size(); i++) {
        uint64_t n = nodes[i];
        // キー推定（node+0x20 近傍の最長 ASCII 連続列）。libc++ の std::string は SSO のレイアウトが
        // 2 通りあり（既定＝先頭にサイズバイト＋+1 から文字 / 旧＝先頭から文字＋末尾にサイズ）、
        // どちらでも読めるよう「最長の印字可能ラン」を採る。非文字列キー（int 等）は空になる。
        uint8_t kb[24]; std::vector<char> kok; readMemoryTolerant(n + 0x20, kb, kok, sizeof(kb));
        std::string key, run;
        for (size_t j = 0; j < sizeof(kb); j++) {
          char c = kok[j] ? (char)kb[j] : 0;
          if (c >= 0x20 && c < 0x7f) { run += c; if (run.size() > key.size()) key = run; }
          else run.clear();
        }
        char hd[80]; snprintf(hd, sizeof(hd), " [%zu] node 0x%llx", i, (unsigned long long)n);
        std::string head = hd; if (!key.empty()) head += "  key:\"" + key + "\"";
        g_output.push_back(head);
        // ノードの内部リンク（__tree の固定レイアウト: +0x00 left / +0x08 right / +0x10 parent /
        // +0x18 color）を 1 行の見出しとして出す。以降の "val" 行（= node+値オフセットの要素）と
        // 何をダンプしているか区別できるように。読めない語は ?? を出す。
        { uint8_t lb[0x19]; std::vector<char> lok; readMemoryTolerant(n, lb, lok, sizeof(lb));
          auto w = [&](int off) -> std::string {
            for (int b = 0; b < 8; b++) if (!lok[off + b]) return std::string("??");
            uint64_t v = 0; for (int b = 0; b < 8; b++) v |= (uint64_t)lb[off + b] << (8 * b);
            char t[20]; snprintf(t, sizeof(t), "0x%llx", (unsigned long long)v); return t; };
          const char* col = !lok[0x18] ? "?" : (lb[0x18] ? "black" : "red");
          g_output.push_back("  lnk left " + w(0) + "  right " + w(8) + "  parent " + w(0x10) + "  color " + col);
        }
        uint64_t vaddr = n + valoff;
        if (vfmt == 's') {                                   // 値を C 文字列として
          std::string str; uint8_t c = 0;
          for (int q = 0; q < 256; q++) { if (!g_session.target().readMemory(vaddr+q, &c, 1)) break; if (c==0) break; str += (c>=0x20 && c<0x7f) ? (char)c : '.'; }
          char hb[40]; snprintf(hb, sizeof(hb), "  val 0x%012llx  ", (unsigned long long)vaddr);
          g_output.push_back(std::string(hb) + "\"" + str + "\"");
        } else {                                             // 数値ダンプ（読めないバイトは **）
          size_t total = (size_t)vcount*vsize; std::vector<uint8_t> buf(total, 0); std::vector<char> vok;
          readMemoryTolerant(vaddr, buf.data(), vok, total);
          g_session.maskBreakpoints(vaddr, buf.data(), total);
          if (derefBytes > 0 && vsize == 8) {
            // 1 ワードずつ出し、その値が読めるアドレス（＝ポインタ）なら指す先を derefBytes だけ入れ子ダンプ。
            // ポインタでない（未マップ）値・NULL は入れ子を出さない（tag/subtag や空スロットは自然に除外される）。
            for (int idx = 0; idx < vcount; idx++) {
              bool allok = true; for (int bb = 0; bb < 8; bb++) if (!vok[(size_t)idx*8 + bb]) { allok = false; break; }
              uint64_t v = 0; for (int bb = 0; bb < 8; bb++) v |= (uint64_t)buf[(size_t)idx*8 + bb] << (8*bb);
              char hb[48]; snprintf(hb, sizeof(hb), "  val 0x%012llx  ", (unsigned long long)(vaddr + (size_t)idx*8));
              g_output.push_back(std::string(hb) + (allok ? formatValue(v, 'x', 8) : "**************"));
              if (!allok || v == 0) continue;
              std::vector<uint8_t> db((size_t)derefBytes, 0); std::vector<char> dok;
              readMemoryTolerant(v, db.data(), dok, (size_t)derefBytes);
              g_session.maskBreakpoints(v, db.data(), (size_t)derefBytes);
              bool anyok = false; for (char c : dok) if (c) { anyok = true; break; }
              if (!anyok) continue;                            // 読めない＝ポインタではない
              std::string what = g_session.describe(v);
              char ab[64]; snprintf(ab, sizeof(ab), "        -> 0x%llx", (unsigned long long)v);
              g_output.push_back(std::string(ab) + (what.empty() ? "" : ("  " + what)));
              for (long off = 0; off < derefBytes; off += 16) {
                char lh[40]; snprintf(lh, sizeof(lh), "          0x%012llx  ", (unsigned long long)(v + (uint64_t)off));
                std::string ln(lh), asc;
                for (int j = 0; j < 16 && off + j < derefBytes; j++) {
                  if (dok[off + j]) { char hx[4]; snprintf(hx, sizeof(hx), "%02x ", db[off+j]); ln += hx; uint8_t c = db[off+j]; asc += (c>=0x20&&c<0x7f)?(char)c:'.'; }
                  else { ln += "** "; asc += '?'; }
                  if (j == 7) ln += " ";
                }
                g_output.push_back(ln + " |" + asc + "|");
              }
            }
          } else {
            int perLine = vsize>=8 ? 2 : vsize>=4 ? 4 : 8;
            for (int idx = 0; idx < vcount; ) {
              char hb[40]; snprintf(hb, sizeof(hb), "  val 0x%012llx  ", (unsigned long long)(vaddr + (size_t)idx*vsize));
              std::string s(hb);
              for (int j = 0; j < perLine && idx < vcount; j++, idx++) {
                bool allok = true; for (int bb = 0; bb < vsize; bb++) if (!vok[(size_t)idx*vsize + bb]) { allok = false; break; }
                if (allok) { uint64_t v = 0; for (int bb = 0; bb < vsize; bb++) v |= (uint64_t)buf[(size_t)idx*vsize + bb] << (8*bb); s += formatValue(v, vfmt, vsize) + "  "; }
                else s += "**  ";
              }
              g_output.push_back(s);
            }
          }
        }
      }
      if (nodes.empty()) g_output.push_back("(エントリなし。空の map か tree アドレスが違います)");
      g_outputTop = 0;
    });
  } else if (cmd == "uselib") {
    std::string a = trimStr(arg);
    if (a.empty()) {
      const std::string& d = g_session.defaultLib();
      g_message = d.empty() ? "既定ライブラリ: (自動＝主実行ファイル)  変更: uselib <名前> / 解除: uselib -"
                            : ("既定ライブラリ: " + d + "  （解除: uselib -）");
    } else if (a == "-") {
      g_session.setDefaultLib("");
      g_message = "既定ライブラリを自動（主実行ファイル）に戻した";
    } else {
      if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
      const Image* im = g_session.images().byName(a);
      if (!im) { g_message = "ライブラリが見つからない: " + a; return; }
      g_session.setDefaultLib(a);
      g_message = "既定ライブラリ: " + im->name + "（式のシンボル名はここを優先して探す）";
    }
  } else if (cmd == "ann") {
    // 自作バイナリにユーザ自身が名前（＋任意でメモ）を付ける。UUID 別のテキストに保存し、
    // 以降 :b <名前> / :sym / 式 で引けて、describe/バックトレースにも出る（条件3）。
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    auto parts = splitComma(arg, 3); // <式>,<名前>[,<メモ>]
    if (parts.size() < 2) { g_message = "使い方: ann <式>,<名前>[,<メモ>]（名前を付ける。メモだけなら :memo）"; return; }
    std::string name = trimStr(parts[1]);
    std::string memo = parts.size() >= 3 ? trimStr(parts[2]) : std::string();
    if (name.empty()) { g_message = "名前が空です（メモだけ付けるなら :memo <式>,<メモ>）"; return; }
    evalAsync(trimStr(parts[0]), [name, memo](bool ok, uint64_t addr, const std::string& eerr) {
      if (!ok) { g_message = "式エラー: " + eerr; return; }
      const Image* im = g_session.images().byAddress(addr);
      if (!im) { g_message = "そのアドレスはどのイメージにも入っていません"; return; }
      std::string err;
      bool r = g_session.annotations().setName(*im, addr, name, err);
      if (r && !memo.empty()) r = g_session.annotations().setMemo(*im, addr, memo, err);
      if (!r) { g_message = "注釈を保存できません: " + err; return; }
      char buf[96]; snprintf(buf, sizeof(buf), "注釈: 0x%llx = %s", (unsigned long long)addr, name.c_str());
      g_message = std::string(buf) + (memo.empty() ? "" : ("  ; " + memo)) + "  → " + Annotations::pathFor(*im);
    });
  } else if (cmd == "memo") {
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    auto parts = splitComma(arg, 2); // <式>,<メモ>
    if (parts.size() < 2) { g_message = "使い方: memo <式>,<メモ>（そのアドレスにメモを付ける／空メモで消す）"; return; }
    std::string memo = trimStr(parts[1]);
    evalAsync(trimStr(parts[0]), [memo](bool ok, uint64_t addr, const std::string& eerr) {
      if (!ok) { g_message = "式エラー: " + eerr; return; }
      const Image* im = g_session.images().byAddress(addr);
      if (!im) { g_message = "そのアドレスはどのイメージにも入っていません"; return; }
      std::string err;
      if (!g_session.annotations().setMemo(*im, addr, memo, err)) { g_message = "メモを保存できません: " + err; return; }
      char buf[96]; snprintf(buf, sizeof(buf), "メモ: 0x%llx", (unsigned long long)addr);
      g_message = std::string(buf) + (memo.empty() ? " を削除" : ("  ; " + memo)) + "  → " + Annotations::pathFor(*im);
    });
  } else if (cmd == "unann") {
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    if (trimStr(arg).empty()) { g_message = "使い方: unann <式>（そのアドレスの注釈を削除）"; return; }
    evalAsync(trimStr(arg), [](bool ok, uint64_t addr, const std::string& eerr) {
      if (!ok) { g_message = "式エラー: " + eerr; return; }
      const Image* im = g_session.images().byAddress(addr);
      if (!im) { g_message = "そのアドレスはどのイメージにも入っていません"; return; }
      std::string err;
      if (!g_session.annotations().remove(*im, addr, err)) { g_message = err; return; }
      char buf[80]; snprintf(buf, sizeof(buf), "注釈を削除: 0x%llx", (unsigned long long)addr);
      g_message = buf;
    });
  } else if (cmd == "anns") {
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    g_session.refreshImages();
    const Image* im = trimStr(arg).empty() ? g_session.images().mainExecutable()
                                           : g_session.images().byName(trimStr(arg));
    if (!im) { g_message = trimStr(arg).empty() ? "主実行ファイルが見つからない" : ("イメージが見つからない: " + trimStr(arg)); return; }
    g_session.annotations().refresh(*im);
    auto anns = g_session.annotations().list(*im);
    g_output.clear();
    std::string p = Annotations::pathFor(*im);
    g_outputTitle = im->name + " の注釈 " + std::to_string(anns.size()) + " 個" + (p.empty() ? "（UUID 無し＝保存不可）" : ("  [" + p + "]"));
    for (const auto& a : anns) {
      uint64_t rt = a.unslid + im->slide;
      char b[512];
      snprintf(b, sizeof(b), "0x%012llx  (unslid 0x%llx)  %s%s%s",
               (unsigned long long)rt, (unsigned long long)a.unslid,
               a.name.empty() ? "(名前なし)" : a.name.c_str(),
               a.memo.empty() ? "" : "   ; ", a.memo.c_str());
      g_output.push_back(b);
    }
    if (g_output.empty()) g_output.push_back("(注釈なし)  :ann <式>,<名前>[,<メモ>] で追加、またはファイルを直接編集");
  } else if (cmd == "scwatch") {
    // syscall 観測（libdtrace 相乗り）。止めずに名前別の回数を集計する（strace 的）。
    // 開始は attach が要るが、状況表示・停止は対象終了後でも使える（集計は残る）。
    std::string a = trimStr(arg);
    // "list [語|mach[:語]]" は有効名の一覧（監視の有無に関係なく使える）。
    if (a == "list" || a.rfind("list ", 0) == 0 || a.rfind("list\t", 0) == 0) {
      size_t sp = a.find_first_of(" \t");
      showSyscallNames(sp == std::string::npos ? std::string() : trimStr(a.substr(sp)));
      return;
    }
    // いま稼働中の dtrace ハンドルが :scstop（停止キャッチポイント）なら、:scwatch からは触らない
    // （観測と停止は同じハンドルを共用するため、状態問い合わせ・停止をモードで対称に切り分ける）。
    bool stopActive = g_session.syscallWatchActive() && g_session.syscallStopMode();
    if (a == "off") {
      if (stopActive) { g_message = "いま稼働中なのは :scstop の停止キャッチポイントです（解除は :scstop off）"; return; }
      if (!g_session.syscallWatchActive()) { g_message = "syscall 監視は動いていません"; return; }
      g_session.stopSyscallWatch();
      g_message = "syscall 監視を停止しました";
    } else if (a.empty()) {
      if (stopActive) { g_message = "syscall 監視は稼働していません（稼働中なのは :scstop の停止キャッチポイント。状況は :scstop）"; return; }
      bool on = g_session.syscallWatchActive();
      uint64_t total = g_session.syscallWatchTotal();
      if (!on && total == 0) { g_message = "syscall 監視: 停止中（:scwatch <名前|all> で開始）"; return; }
      g_output.clear();
      if (g_session.syscallWatchTraceMode()) {
        // 引数・戻り値つきトレース（名指し監視）。新しい順に直近の呼び出しを出す。
        auto lines = g_session.syscallWatchTrace();
        g_outputTitle = std::string("syscall トレース ") + (on ? "[稼働中 " : "[停止 ") + g_session.syscallWatchFilter() +
                        "]  総計 " + std::to_string(total) + " 回" + (on ? "（:scwatch off で停止）" : "");
        for (auto it = lines.rbegin(); it != lines.rend(); ++it) g_output.push_back(*it);
        if (g_output.empty()) g_output.push_back("(まだ発火なし)");
      } else {
        // 全件は名前別カウント（多い順）。
        auto counts = g_session.syscallWatchCounts();
        std::sort(counts.begin(), counts.end(),
                  [](const std::pair<std::string, uint64_t>& x, const std::pair<std::string, uint64_t>& y) { return x.second > y.second; });
        g_outputTitle = std::string("syscall 監視 ") + (on ? "[稼働中 " : "[停止 ") + g_session.syscallWatchFilter() +
                        "]  総計 " + std::to_string(total) + " 回" + (on ? "（:scwatch off で停止）" : "");
        for (const auto& c : counts) { char b[288]; snprintf(b, sizeof(b), "%-28s %llu", c.first.c_str(), (unsigned long long)c.second); g_output.push_back(b); }
        if (g_output.empty()) g_output.push_back("(まだ発火なし)");
      }
    } else {
      if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
      std::string err;
      std::string filter = (a == "all") ? std::string() : a; // "" = 全件
      if (!g_session.startSyscallWatch(filter, err)) { g_message = "syscall 監視の開始に失敗: " + err; return; }
      bool tr = g_session.syscallWatchTraceMode();
      g_message = std::string(tr ? "syscall トレースを開始 [" : "syscall 監視を開始 [") + (a == "all" ? std::string("all") : a) +
                  (tr ? "]（引数・戻り値つき。:scwatch で一覧 / :scwatch off で停止）" : "]（:scwatch で状況 / :scwatch off で停止）");
    }
  } else if (cmd == "scstop") {
    // syscall 停止キャッチポイント（Phase 2）。マッチした syscall/Mach トラップが発火した瞬間に
    // カーネル（dtrace の stop()）が対象を凍結し、通常のブレイクと同じく検査できる。cont で次の
    // 発火まで走る。dtrace ハンドルは観測版（:scwatch）と共用なので両者は排他。filter 書式も同じ。
    std::string a = trimStr(arg);
    // "list [語|mach[:語]]" は有効名の一覧（:scwatch list と同じ。attach 前でも確認できる）。
    if (a == "list" || a.rfind("list ", 0) == 0 || a.rfind("list\t", 0) == 0) {
      size_t sp = a.find_first_of(" \t");
      showSyscallNames(sp == std::string::npos ? std::string() : trimStr(a.substr(sp)));
      return;
    }
    if (a == "off") {
      if (!(g_session.syscallWatchActive() && g_session.syscallStopMode())) { g_message = "停止キャッチポイントは設定されていません"; return; }
      g_session.stopSyscallWatch();
      g_message = "syscall 停止キャッチポイントを解除しました";
    } else if (a.empty()) {
      bool on = g_session.syscallWatchActive() && g_session.syscallStopMode();
      if (!on) { g_message = "syscall 停止キャッチポイント: 未設定（:scstop <名前|all|mach[:<名前>]> で設定）"; return; }
      g_message = std::string("syscall 停止キャッチポイント: 稼働中 [") + g_session.syscallWatchFilter() +
                  "]  命中 " + std::to_string(g_session.syscallWatchTotal()) + " 回（:scstop off で解除）";
    } else {
      if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
      std::string err;
      std::string filter = (a == "all") ? std::string() : a; // "" = 全件
      if (!g_session.startSyscallStop(filter, err)) { g_message = "停止キャッチポイントの設定に失敗: " + err; return; }
      g_message = "syscall 停止キャッチポイントを設定 [" + a + "]（発火で停止。:scstop off で解除）";
    }
  } else if (cmd == "seg") {
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    const Image* im = arg.empty() ? g_session.images().mainExecutable() : g_session.images().byName(arg);
    if (!im) { g_message = arg.empty() ? "主実行ファイルが見つからない" : ("イメージが見つからない: " + arg); return; }
    g_output.clear(); g_outputTitle = "セグメント " + im->name + "（slide 0x" + [&]{ char h[24]; snprintf(h,sizeof(h),"%llx",(unsigned long long)im->slide); return std::string(h); }() + "）";
    for (const auto& s : im->segments) {
      uint64_t a = s.vmaddr + im->slide;
      char b[320]; snprintf(b, sizeof(b), "0x%012llx-0x%012llx  %-12s  vmsize 0x%llx", (unsigned long long)a, (unsigned long long)(a + s.vmsize), s.name.c_str(), (unsigned long long)s.vmsize);
      g_output.push_back(b);
    }
    if (g_output.empty()) g_output.push_back("(セグメント情報なし)");
  } else if (cmd == "p" || cmd.rfind("p/", 0) == 0) {
    // 式の値を表示（p=10進+16進, p/x=16進, p/d=10進）。
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    char fmt = (cmd.size() > 2) ? cmd[2] : 0;
    if (arg.empty()) { g_message = "使い方: p <式>（p/x 16進, p/d 10進）"; return; }
    evalAsync(arg, [fmt, arg](bool ok, uint64_t v, const std::string& eerr) {
      if (!ok) { g_message = "式エラー: " + eerr; return; }
      char m[128];
      if (fmt == 'x') snprintf(m, sizeof(m), "0x%llx", (unsigned long long)v);
      else if (fmt == 'd') snprintf(m, sizeof(m), "%lld", (long long)v);
      else snprintf(m, sizeof(m), "0x%llx (%lld)", (unsigned long long)v, (long long)v);
      g_message = trimStr(arg) + " = " + m;
    });
  } else if (cmd == "setmem" || cmd == "setmem1" || cmd == "setmem2" || cmd == "setmem4" || cmd == "setmem8") {
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    auto parts = splitComma(arg, 2);
    if (parts.size() < 2) { g_message = "使い方: setmem[1/2/4/8] <式>,<値>  /  setmem <式>,<HEX列>"; return; }
    // 値側は先にその場で解釈し、アドレス式だけ非同期評価する（重いシンボル探索でも UI を固めない）。
    std::vector<uint8_t> bytes;
    if (cmd == "setmem") { // バイト列（HEX）をそのまま書く
      if (!parseHexBytes(parts[1], bytes)) { g_message = "HEX 列が不正（偶数桁の 16 進で。例: setmem $rsp,9090CC）"; return; }
    } else {              // N バイトの値を書く（リトルエンディアン）
      int size = cmd[6] - '0';
      Expression ex(g_session); ex.setRegState(viewRegSnapshot()); uint64_t val = 0; std::string eerr;
      if (!ex.eval(trimStr(parts[1]), val, eerr)) { g_message = "式エラー: " + eerr; return; }
      for (int i = 0; i < size; i++) bytes.push_back((uint8_t)((val >> (8*i)) & 0xff));
    }
    evalAsync(trimStr(parts[0]), [bytes](bool ok, uint64_t addr, const std::string& eerr) {
      if (!ok) { g_message = "式エラー: " + eerr; return; }
      if (g_session.target().writeMemory(addr, bytes.data(), bytes.size())) {
        char m[96]; snprintf(m, sizeof(m), "0x%llx に %zu バイト書き込み", (unsigned long long)addr, bytes.size()); g_message = m;
      } else g_message = "書き込み失敗（アドレスを確認）";
    });
  } else if (cmd == "memset") {
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    auto parts = splitComma(arg, 3);
    if (parts.size() < 3) { g_message = "使い方: memset <式>,<値>,<サイズ>"; return; }
    // 値・サイズは先にその場で解釈し、アドレス式だけ非同期評価する。
    Expression ex(g_session); ex.setRegState(viewRegSnapshot()); uint64_t val = 0, size = 0; std::string eerr;
    if (!ex.eval(trimStr(parts[1]), val, eerr) || !ex.eval(trimStr(parts[2]), size, eerr)) {
      g_message = "式エラー: " + eerr; return;
    }
    if (size == 0 || size > (1u << 24)) { g_message = "サイズは 1〜16MB"; return; }
    evalAsync(trimStr(parts[0]), [val, size](bool ok, uint64_t addr, const std::string& eerr) {
      if (!ok) { g_message = "式エラー: " + eerr; return; }
      std::vector<uint8_t> buf((size_t)size, (uint8_t)(val & 0xff));
      if (g_session.target().writeMemory(addr, buf.data(), buf.size())) {
        char m[96]; snprintf(m, sizeof(m), "0x%llx を 0x%02x で %llu バイト埋めた", (unsigned long long)addr, (unsigned)(val&0xff), (unsigned long long)size); g_message = m;
      } else g_message = "書き込み失敗";
    });
  } else if (cmd == "wf" || cmd == "rf") {
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    auto parts = splitComma(arg, 3); // addr, size, path（path は残り全部）
    if (parts.size() < 3) { g_message = std::string("使い方: ") + cmd + " <式>,<サイズ>,<パス>"; return; }
    // サイズ・パスは先にその場で解釈し、アドレス式だけ非同期評価する。
    Expression ex(g_session); ex.setRegState(viewRegSnapshot()); uint64_t size = 0; std::string eerr;
    if (!ex.eval(trimStr(parts[1]), size, eerr)) { g_message = "式エラー: " + eerr; return; }
    std::string path = trimStr(parts[2]);
    if (path.empty() || size == 0 || size > (1u << 28)) { g_message = "パス必須・サイズは 1〜256MB"; return; }
    evalAsync(trimStr(parts[0]), [cmd, size, path](bool ok, uint64_t addr, const std::string& eerr) {
      if (!ok) { g_message = "式エラー: " + eerr; return; }
      if (cmd == "wf") { // 対象メモリ → ファイル
        std::vector<uint8_t> buf((size_t)size); size_t got = 0;
        if (!g_session.target().readMemory(addr, buf.data(), buf.size(), &got) || got == 0) { g_message = "メモリを読めない"; return; }
        FILE* f = fopen(path.c_str(), "wb");
        if (!f) { g_message = "ファイルを開けない: " + path; return; }
        size_t wrote = fwrite(buf.data(), 1, got, f); fclose(f);
        char m[160]; snprintf(m, sizeof(m), "0x%llx から %zu バイトを書き出し → %s", (unsigned long long)addr, wrote, path.c_str()); g_message = m;
      } else {           // ファイル → 対象メモリ
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) { g_message = "ファイルを開けない: " + path; return; }
        std::vector<uint8_t> buf((size_t)size); size_t got = fread(buf.data(), 1, buf.size(), f); fclose(f);
        if (got == 0) { g_message = "ファイルが空か読めない"; return; }
        if (g_session.target().writeMemory(addr, buf.data(), got)) {
          char m[160]; snprintf(m, sizeof(m), "%s の %zu バイトを 0x%llx へ書き込み", path.c_str(), got, (unsigned long long)addr); g_message = m;
        } else g_message = "メモリへ書き込めない";
      }
    });
  } else if (cmd == "restoretext" || cmd == "rtext") {
    // __TEXT セグメントの内容をディスク上の実行ファイルから復元する。 restoretext [イメージ名]（省略=主実行ファイル）
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    std::string a = trimStr(arg);
    const Image* im = a.empty() ? g_session.images().mainExecutable() : g_session.images().byName(a);
    if (!im) { g_message = a.empty() ? "主実行ファイルが見つかりません" : ("イメージが見つかりません: " + a); return; }
    std::string eerr;
    size_t n = g_session.restoreTextSegment(*im, eerr);
    if (n == 0) { g_message = "__TEXT 復元に失敗: " + eerr; return; }
    char m[192]; snprintf(m, sizeof(m), "%s の __TEXT を復元しました（%zu バイトをディスクのファイルから書き戻し）", im->name.c_str(), n);
    g_message = m;
  } else if (cmd == "nz" || cmd == "nonzero") {
    // 範囲の 0 以外データ領域を列挙。 nz <開始>,<終了>[,<表示バイト数>]  /  nz <開始>,+<サイズ>[,<表示バイト数>]
    // 第2引数が '+' 始まりならサイズ、そうでなければ終了アドレス。第3引数=各領域で中身を何バイト見せるか
    // （0 または省略で領域全体）。領域の区切り（0 が続いたら切る閾値）は 8 バイト固定。
    if (!g_session.isAttached()) { g_message = "先に attach してください"; return; }
    auto parts = splitComma(arg, 3);
    if (parts.size() < 2) { g_message = "使い方: nz <開始>,<終了>[,<表示バイト数>]  または  nz <開始>,+<サイズ>[,<表示バイト数>]（0 以外のデータ領域を列挙。表示バイト数 0=全部・既定）"; return; }
    std::string second = trimStr(parts[1]);
    bool sizeMode = !second.empty() && second[0] == '+';
    if (sizeMode) second = trimStr(second.substr(1));
    Expression ex(g_session); ex.setRegState(viewRegSnapshot()); uint64_t v = 0, showN = 0; std::string eerr;
    if (!ex.eval(second, v, eerr)) { g_message = std::string(sizeMode ? "サイズ式エラー: " : "終了アドレス式エラー: ") + eerr; return; }
    if (parts.size() >= 3 && !trimStr(parts[2]).empty() && !ex.eval(trimStr(parts[2]), showN, eerr)) { g_message = "表示バイト数の式エラー: " + eerr; return; }
    evalAsync(trimStr(parts[0]), [sizeMode, v, showN](bool ok, uint64_t start, const std::string& eerr) {
      if (!ok) { g_message = "開始アドレス式エラー: " + eerr; return; }
      uint64_t size;
      if (sizeMode) size = v;
      else { if (v <= start) { g_message = "終了アドレスは開始アドレスより後にしてください"; return; } size = v - start; }
      if (size == 0 || size > (1u << 28)) { g_message = "範囲サイズは 1〜256MB にしてください"; return; }
      NzScan r = scanNonZero(start, size, 8); // 区切りは 8 バイト固定
      const char* tnote = r.truncated ? "（以降は読めず途中まで）" : "";
      if (r.regions.empty()) {
        char m[192];
        if (r.truncated && r.scanned == 0) snprintf(m, sizeof(m), "0x%llx のメモリを読めません", (unsigned long long)start);
        else snprintf(m, sizeof(m), "範囲 [0x%llx, 0x%llx) の %llu バイトは全て 0%s",
                      (unsigned long long)start, (unsigned long long)(start + size), (unsigned long long)r.scanned, tnote);
        g_message = m; g_output.clear(); g_outputTitle.clear();
        return;
      }
      g_output.clear(); g_outputTop = 0;
      char th[256];
      snprintf(th, sizeof(th), "0以外データ領域 %zu 個  [0x%llx, 0x%llx)  非0 %llu / 走査 %llu バイト%s",
               r.regions.size(), (unsigned long long)start, (unsigned long long)(start + size),
               (unsigned long long)r.nonZero, (unsigned long long)r.scanned, tnote);
      g_outputTitle = th;
      uint64_t budget = 0x40000; // 表示バイト総量の安全上限（256KB）。超えたら以降は中身省略。
      bool budgetHit = false;
      std::vector<uint8_t> rbuf;
      for (const auto& reg : r.regions) {
        uint64_t show = (showN == 0) ? reg.len : std::min<uint64_t>(showN, reg.len); // 0=全部
        if (show > budget) { show = budget; budgetHit = true; }
        budget -= show;
        bool more = show < reg.len; // 全部は見せ切れていない
        char head[160];
        snprintf(head, sizeof(head), "%s  +0x%llx (%lluB)",
                 fmtAddr(reg.addr, 12).c_str(), (unsigned long long)reg.len, (unsigned long long)reg.len);
        if (show <= 16) { // 1 行に収める（先頭プレビュー）
          int n = (int)std::min<uint64_t>(show, (uint64_t)reg.previewLen);
          std::string hex, asc;
          for (int i = 0; i < n; i++) { char hb[4]; snprintf(hb, sizeof(hb), "%02x ", reg.preview[i]); hex += hb; unsigned char c = reg.preview[i]; asc += isprint(c) ? (char)c : '.'; }
          char line[320];
          snprintf(line, sizeof(line), "%s  %-48s \"%s\"%s", head, hex.c_str(), asc.c_str(), more ? "…" : "");
          g_output.push_back(line);
        } else { // ヘッダ＋ヘクスダンプ（16バイト/行）
          g_output.push_back(head);
          rbuf.assign((size_t)show, 0); size_t got = 0;
          g_session.target().readMemory(reg.addr, rbuf.data(), rbuf.size(), &got);
          for (size_t o = 0; o < got; o += 16) {
            std::string hex, asc;
            for (size_t i = 0; i < 16 && o + i < got; i++) { char hb[4]; snprintf(hb, sizeof(hb), "%02x ", rbuf[o+i]); hex += hb; unsigned char c = rbuf[o+i]; asc += isprint(c) ? (char)c : '.'; }
            char line[320];
            snprintf(line, sizeof(line), "    +0x%-5llx %-48s \"%s\"", (unsigned long long)o, hex.c_str(), asc.c_str());
            g_output.push_back(line);
          }
          if (more) g_output.push_back("    …（以降省略）");
        }
      }
      if (budgetHit) g_output.push_back("（表示バイト総量の上限 256KB に達したため一部省略。領域の一覧は完全です）");
      g_message.clear();
    });
  } else if (cmd == "intel" || cmd == "atandt" || cmd == "att") {
    bool intel = (cmd == "intel");
    Disassembler::setIntelSyntax(intel); // 以降に生成される逆アセンブラへ効く（x86 のみ）
    g_message = std::string("逆アセンブル記法: ") + (intel ? "Intel" : "AT&T") + "（次の描画から）";
  } else if (cmd == "baseoff" || cmd == "baseon") {
    g_baseRelative = (cmd == "baseoff"); // baseoff=イメージ先頭からの相対値 / baseon=実アドレス(既定)
    g_message = std::string("逆アセンブルのアドレス表示: ") + (g_baseRelative ? "イメージ先頭からの相対値" : "実アドレス");
  } else if (cmd == "autocmd") {
    // dylib ロード時の commands/<UUID>.ta2cmd 自動適用の ON/OFF 切替・状態表示。
    std::string a = trimStr(arg);
    if (a == "on")       g_autocmd = true;
    else if (a == "off") g_autocmd = false;
    else if (!a.empty()) { g_message = "使い方: autocmd [on|off]（省略で状態表示）"; return; }
    g_message = std::string("dylib ロード時の UUID コマンド(…/ta2debug/commands/<UUID>.ta2cmd)自動適用: ") + (g_autocmd ? "ON" : "OFF");
  } else if (cmd == "anchor") {
    // アドレス表示のアンカーを設定。以降、絶対アドレスは「<式>±0xNN」で表示（生アドレスは置換）。
    // 式はシンボル/注釈名/$reg/数値など。停止ごとに再評価（$rdi 等は追従）。解除は anchor -、現在値は anchor。
    std::string a = trimStr(arg);
    if (a.empty()) {
      if (g_anchorExpr.empty()) g_message = "アンカー未設定（設定: anchor <式>  例 anchor $rdi / anchor main。解除: anchor -）";
      else {
        refreshAnchor();
        char b[160];
        if (g_anchorValid) snprintf(b, sizeof(b), "アンカー: %s = 0x%llx（絶対アドレスは %s±0xNN で表示）", g_anchorExpr.c_str(), (unsigned long long)g_anchorVal, g_anchorExpr.c_str());
        else snprintf(b, sizeof(b), "アンカー: %s（今は評価できず＝従来表示。停止中に再評価）", g_anchorExpr.c_str());
        g_message = b;
      }
    } else if (a == "-" || a == "off") {
      g_anchorExpr.clear(); g_anchorValid = false;
      g_message = "アンカー解除（アドレスは通常の 0x… 表示に戻した）";
    } else {
      // 式として妥当か、今その場で一度評価してみる（停止中なら値も表示）。
      g_anchorExpr = a; refreshAnchor();
      char b[192];
      if (g_anchorValid) snprintf(b, sizeof(b), "アンカー設定: %s = 0x%llx（以降アドレスは %s±0xNN で表示）", a.c_str(), (unsigned long long)g_anchorVal, a.c_str());
      else snprintf(b, sizeof(b), "アンカー設定: %s（停止中でないか未解決。停止時に評価して反映）", a.c_str());
      g_message = b;
    }
  } else if (cmd == "mouse") {
    // マウス通知の ON/OFF。OFF 中は端末標準のドラッグ選択・コピーが戻る（クリック操作は無効になる）。
    bool on = g_term.mouseOn();
    if (arg == "on") on = true; else if (arg == "off") on = false; else on = !on; // 省略＝トグル
    g_term.setMouse(on);
    g_message = std::string("マウス操作: ") + (on ? "ON（クリック/ダブルクリック/ホイール有効）"
                                               : "OFF（端末でドラッグ選択・コピー可。:mouse on で再開）");
  } else if (cmd == "dr") {
    if (g_state != UiState::Stopped) { g_message = "dr は停止中のみ参照できます"; return; }
    std::vector<uint8_t> ds(g_session.arch().debugStateCount() * sizeof(natural_t), 0);
    if (!g_session.target().getDebugState(g_session.stopThread(), ds.data())) { g_message = "デバッグレジスタを取得できない"; return; }
    auto drs = g_session.arch().debugRegisters(ds.data());
    if (drs.empty()) { g_message = "このアーキはデバッグレジスタ表示未対応"; return; }
    g_output.clear(); g_outputTitle = "デバッグレジスタ";
    for (auto& r : drs) { char b[80]; snprintf(b, sizeof(b), "%-9s = 0x%016llx", r.name.c_str(), (unsigned long long)r.value); g_output.push_back(b); }
  } else if (cmd == "help" || cmd == "h" || cmd == "?") {
    g_output.clear(); g_outputTitle = "ta2debug ヘルプ";
    const char* H[] = {
      "\x1b[36m― キー操作 ―\x1b[0m",
      "  \x1b[2m[実行制御]\x1b[0m",
      "    c        継続（シンボル探索中に押すと「予約」＝張り終えてから再開。設置失敗/ESC 中止なら予約を取消し停止のまま）",
      "    s        ステップイン",
      "    n        ステップオーバ（call は戻り先にソフト一時ブレイク INT3/BRK を置いて飛ばす）",
      "    N        ステップオーバ（Shift+N。戻り先を HW ブレイク＝デバッグレジスタで張る。バッチは nh）",
      "    a        auto: 次の call / syscall / ret の手前まで自動継続（= :auto all、Ctrl+C で中断）",
      "             ret は末尾呼び出しの出口（pop %rbp の次が ret でない）でも止まる",
      "    R        再起動（:run した対象を同じ引数・同じアドレスで起動し直す）",
      "    Ctrl+C   実行中を割り込み停止 / auto 中は停止",
      "",
      "  \x1b[2m[カーソル移動・表示]\x1b[0m",
      "    ↑ / ↓      選択カーソル(▸)を 1 命令上下へ（枠端で自動スクロール。s/n/c で現在位置へ戻る）",
      "    Ctrl+F / B  カーソルを 1 ページ上下へ（表示はカーソルに追従）",
      "    Tab        逆アセンブル ⇔ スレッド選択 を切替（スレッド側は ↑↓ で表示切替。★=停止 👁=表示中）",
      "    l / L      レイアウト切替（順 / 逆）",
      "    1 / 2 / 3  レジスタ / バックトレース / スレッド の表示トグル      0  全表示",
      "",
      "  \x1b[2m[ブレイク・シンボル]\x1b[0m",
      "    b        カーソル行（未選択なら現在位置）のブレイクをトグル（有れば解除／無ければ設定）",
      "    t        カーソル行に一度きり（one-shot）ブレイク（命中したら自動削除）。既にあれば解除",
      "    e        ブレイク編集オーバレイ（= :be。一覧→削除 / 有効無効 / Soft⇄Hard / 条件編集）",
      "    m        カーソル行にユーザシンボルを登録／編集（func<0詰16進>。= :ann 即実行）",
      "    w        今のブレイクを永続化（次回 :run で自動復元。無操作の終了では維持＝勝手に消さない）",
      "             dlopen で後から読むライブラリのブレイクも、ロードされた瞬間に自動装着する",
      "             \x1b[2m印: ●SW赤  ◆HW黄  ◆ウォッチ水  ○/◇無効\x1b[0m",
      "",
      "  \x1b[2m[マウス]\x1b[0m",
      "    クリック           命令行へカーソル移動",
      "    ダブルクリック     その行のブレイクをトグル",
      "    Option+クリック    呼び出し先（なければ行自身）の逆アセンブルへジャンプ",
      "    Shift+クリック     そこにブレイクを設定／解除",
      "    ホイール           逆アセンブル枠をスクロール",
      "    ドラッグ           範囲選択→離すとコピー（pbcopy / OSC52。:mouse off で端末側の選択へ）",
      "    Option+ドラッグ    矩形（ブロック）選択→離すとコピー",
      "",
      "  \x1b[2m[その他]\x1b[0m",
      "    :        コマンド入力",
      "    q        終了",
      "    出力オーバレイ（help/img/syms/reg 等）: ↑↓・Space/b ページ   g/G 先頭末尾   Enter 続き(dis)   ESC・q 閉じる",
      "    :x のオーバレイは↑↓で 1 行・Ctrl+F/Ctrl+B で 1 画面ぶん表示アドレスを前後（メモリを辿る）。Enter で次画面",
      "    :syms のオーバレイは文字入力でその場で曖昧（部分列）フィルタ、Tab で並び替え（アドレス順↔名前順）、Ctrl+U で絞込クリア",
      "      ↑↓/Ctrl+F/B で選択（反転）、Enter で選択シンボルにブレイクをトグル（● 印）",
      "      独自定義シンボル（注釈）も一覧に混ぜて * 印で表示。Ctrl+E でその表示／除外を切替",
      "\x1b[36m― アタッチ／起動 ―\x1b[0m",
      "  :attach [pid]              pid 省略でプロセス一覧から選択",
      "  :run <パス> [引数...]      バイナリを起動してデバッグ（エントリ手前で停止）。子は呼び出しユーザへ降格",
      "  :runroot <パス> [引数...]  子を降格せず root のまま起動（root 権限が要るプログラム向け。別名 :runasroot）",
      "  :restart / :rerun (R キー) :run した対象を同じ引数・同じアドレスで起動し直す（ブレイクも張り直す。run/runroot の選択も踏襲）",
      "  :detach                    デタッチ（attach は動き続ける／:run した子は終了させる）",
      "\x1b[36m― ブレイクポイント ―\x1b[0m",
      "  :b  <式>                   ソフトブレイク（INT3/BRK）。未ロードのライブラリのシンボルは予約し、ロード後に自動設定",
      "  :bh <式>                   ハードウェア実行ブレイク（デバッグレジスタ）。未ロードなら同様に予約",
      "  :tb <式> / :tbh <式>        一度きりブレイク（命中したら自動削除）。tb=ソフト / tbh=HW。未ロードなら予約",
      "  :w  <式> [1/2/4/8] [r|w|rw] ウォッチポイント（データ監視・既定 8 バイト書込）。未ロードなら同様に予約",
      "  :bl                        一覧（● SW / ◆ HW / [W] ウォッチ, [無効] / (Nhit)、P番号=予約（未ロード））",
      "  :be / :bedit（e キー）      ブレイク編集オーバレイ: 一覧→選択→d 削除 / e 有効無効 / h Soft⇄Hard / a アドレス / s サイズ / r アクセス",
      "  :bd <#番号|P予約番号|式>   ブレイクを削除",
      "  :bt <#番号|式>             ブレイクの有効⇄無効を切替",
      "\x1b[36m― 参照 ―\x1b[0m",
      "  :reg [名前]                レジスタ一覧／1 本（停止中）",
      "  :reg xmm[N] / vN           ベクタ/浮動小数レジスタ（x86 xmm0-15 / arm64 v0-31、128bit）。float/double 解釈(f32×4/f64×2)も併記",
      "  :dr                        デバッグレジスタ（x86 dr0-7 / arm64 bvr/bcr/wvr/wcr）",
      "  :p <式>  :p/x  :p/d         式の値を表示（10進+16進 / 16進 / 10進）",
      "  :intel / :atandt           逆アセンブルの記法を Intel / AT&T(既定) に切替（x86）",
      "  :baseoff / :baseon         逆アセンブルのアドレスを イメージ先頭相対 / 実アドレス(既定) で表示",
      "  :autocmd [on|off]          dylib ロード時に commands/<UUID>.ta2cmd を自動適用する機能の切替（既定 ON。起動時 --no-autocmd で OFF）",
      "  :anchor <式> / :anchor -   アドレス表示のアンカー設定/解除。設定中は絶対アドレスを <式>±0xNN で表示（例 anchor $rdi / anchor main）。停止ごとに再評価",
      "  :mouse [on|off]            マウス操作の ON/OFF（省略でトグル）。ON=クリック/ドラッグ選択コピー、OFF=端末側の選択に戻す",
      "  :dis [<式>]                逆アセンブル画面をそのアドレスへ移動（省略で現在 PC へ。以降 ↑↓/Ctrl+F）",
      "  :x <式> [バイト数]         メモリ 16 進ダンプ（バイト数省略で画面いっぱい。ブレイク領域は元バイト表示）",
      "  :x/<個数><書式><サイズ> <式>  書式付き（書式 x d u o t c i s f a / サイズ b h w g。個数は書式内）",
      "  :x                         前回の続き（オーバレイ表示中は Enter でも）",
      "  :nz <開始>,<終了>[,<表示B>]    範囲の 0 以外データ領域を列挙（0 が 8B 以上続いたら領域を切る）。第3引数=各領域で中身を何バイト見せるか（0 または省略で全部）",
      "  :nz <開始>,+<サイズ>[,<表示B>]  同上（開始＋サイズ指定。第2引数が + 始まりならサイズ）。全て 0 なら一行で報告",
      "  :sym <式>                  アドレスのシンボルを表示",
      "  :img / :libs               読込イメージ（ライブラリ）一覧",
      "  :seg [名前]                セグメント一覧",
      "  :what <式>                 アドレスの正体を推定（コード/データ/定数/スタック/ヒープ/vtable/関数ポインタ。セグメント・セクション・シンボルも。vtable を指せば C++ オブジェクト=CPP<offset> と推定）",
      "  :fnsize [<式>]             関数サイズ(バイト数)を推定（省略で選択/現在PC）。隣接シンボル差分とプロローグ走査の内側を採り末尾パディング除外",
      "  :syms <ライブラリ> [絞込]   そのライブラリのシンボル一覧（省略で既定ライブラリ）。独自定義(注釈)も * 印で混在。対話は曖昧フィルタ・Tab 並び替え・Ctrl+E 独自定義の表示切替",
      "  :struct <型名>,<式>        指定アドレスのメモリを DWARF の型として展開表示（-g/dSYM 要。例: struct Point,$rsp）",
      "  :types [絞込]              DWARF の型名一覧（構造体/共用体/enum/typedef）。:struct と併用",
      "  :map[/書式] <tree式> [値オフセット=0x20] [件数|-] [ポインタ先バイト数]  libc++ の std::map/set（__tree）を辿り各要素を表示",
      "                             （値は examine 書式・既定 /4xg。map の値は 0x38 等。第4引数>0 で値ワードがポインタなら指す先をそのバイト数だけ入れ子ダンプ）",
      "                             各ノードは key:/ lnk（left/right/parent/color）/ val（node+値オフセット）とラベル付きで表示",
      "  :uselib [<名前>|-]          式でライブラリ名省略時に先に探す既定ライブラリを 表示 / 設定 / 解除",
      "\x1b[36m― 注釈（自分で付ける名前・メモ） ―\x1b[0m",
      "  :ann <式>,<名前>[,<メモ>]   そのアドレスに名前を付ける（以降 :b <名前> / 式で引ける・表示にも出る）",
      "  :memo <式>,<メモ>          そのアドレスにメモを付ける（空メモで削除）",
      "  :unann <式>                注釈を削除",
      "  :anns [<ライブラリ>]        注釈一覧（省略で主実行ファイル）。保存先ファイルのパスも表示",
      "\x1b[36m― システムコール監視（libdtrace・止めずに観測） ―\x1b[0m",
      "  :scwatch <名前>            その BSD syscall を引数・戻り値つきでトレース（例 :scwatch write）",
      "  :scwatch all               全 BSD syscall を名前別の回数で集計（引数なし）",
      "  :scwatch mach[:<名前>]     Mach トラップ。mach:<名前> は引数つきトレース / mach は全件集計",
      "  :scwatch list [語]         使える syscall/Mach トラップ名の一覧（語で絞り込み。例 :scwatch list port）",
      "  :scwatch                   監視状況（トレース行 or 回数）を表示",
      "  :scwatch off               監視停止",
      "  :scstop <名前|all|mach[:<名前>]>  その syscall/トラップ発火で対象を停止（ブレイク相当。c で次の発火まで走る）",
      "  :scstop list [語]          使える名前の一覧（:scwatch list と同じ）",
      "  :scstop                    停止キャッチポイントの状況",
      "  :scstop off                解除（:scwatch と排他）",
      "  注釈は UUID 別のテキストに保存（~/Library/Application Support/ta2debug/annotations/<UUID>.t2a）。",
      "  手編集でき（TAB 区切り）、起動中に外部で更新されても自動で読み直します。stripped な自作バイナリに有効。",
      "\x1b[36m― 書き換え ―\x1b[0m",
      "  :reg <名前>=<式>           レジスタへ書込（al/ah/ax/eax/r8w 等の部分レジスタも可）",
      "  :setmem1/2/4/8 <式>,<値>   N バイトの値を書込",
      "  :setmem <式>,<HEX列>       バイト列（例 $rsp,9090CC）",
      "  :memset <式>,<値>,<サイズ> 1 バイト値で埋める",
      "  :wf <式>,<サイズ>,<パス>   メモリをファイルへ書出",
      "  :rf <式>,<サイズ>,<パス>   ファイルをメモリへ",
      "  :restoretext [イメージ名]  __TEXT セグメントをディスクの実行ファイルから復元（省略=主実行ファイル。自己書換/パッチを元に戻す）",
      "  :call <func>(<引数>, …)    対象内で関数を呼び戻り値を返す（停止中）。例 call malloc(0x20) / call foo(1, $rdi)。整数/ポインタのみ・レジスタ渡し本数まで",
      "\x1b[36m― 例外（クラッシュ）検知 ―\x1b[0m",
      "  不正メモリ参照・不正命令・算術例外で対象が落ちると自動で停止し ⚠ を表示します。",
      "  停止後はレジスタ/メモリ/バックトレースを確認でき、c で対象を通常どおり終了させます。",
      "\x1b[36m― 自動解析（操作不要・停止時に出る） ―\x1b[0m",
      "  バックトレース: CFI（compact unwind / DWARF eh_frame）で正確化。関数入口・IP=0・stub でも呼び元を復元。",
      "  syscall 直前で停まると呼ぶ内容を解析表示（例 write(1, 0x.., 14) \"hi\"）。Mach トラップ・引数フラグ・mach_msg も分解。",
      "  sysctl/sysctlbyname は MIB をドット名へ翻訳（例 \"kern.osrelease\"＝カーネルバージョン）。",
      "  直値の call/jmp/分岐（例 jmp 0x…）は飛び先にシンボルを添える（\"; func+0x..\"）。",
      "  PC が間接 call/jmp（例 callq *%rax、*(%rbp)、*off(%rip)）のとき、実行前でもレジスタ状況から飛び先を解いて",
      "    \"; → 0x… <シンボル>\" と補足表示（既知シンボルならアドレスと両方。jmp 系も同じ）。",
      "  PLT/スタブは \"symbol stub for: X\" と解決表示。C++ 名はデマングルしテンプレートを省略（std::map<…>）。",
      "  文字列を引数にとる既知関数（dlsym/strcmp/getenv/open 等）の call は引数の中身も表示（\"; → dlsym(0x.., \\\"printf\\\")\"）。",
      "\x1b[36m― その他 ―\x1b[0m",
      "  コマンド入力行: ←→ でカーソル移動（クリックでも移動）・挿入編集。BS=手前/Ctrl+D=後ろを削除、Ctrl+A/E=行頭/行末、Tab=補完",
      "  :help / :h / :?            このヘルプ",
      "  :q                         終了",
      "  非対話(バッチ): ta2debug -b <対象> -o \"cmd\" …（AI/スクリプト向け）。script 制御 onexit・timeout・# コメント等は -h",
      "",
      "\x1b[2m式には 16進(0x..)/10進、シンボル名、レジスタ名、main+0x10 のような加減算が使えます。\x1b[0m",
      "\x1b[2mlib＝既定ライブラリ（uselib、無ければ主実行ファイル）の基底、current＝いま PC が居るイメージの基底。\x1b[0m",
    };
    for (const char* line : H) g_output.push_back(line);
  } else if (cmd == "onexit") {
    // バッチ専用コマンド（batchExec で処理）。TUI にはイベントループがあり終了/停止は即時に反映されるので
    // 「スクリプトを打ち切る」概念が無い。誤って TUI で打たれたとき、未知コマンド扱いにせず案内する。
    g_message = "onexit はバッチ専用です（-b のスクリプト制御。CLI では --stop-on-exit）。TUI では不要です";
  } else if (cmd == "timeout") {
    // バッチ専用（batchExec で処理）。TUI は対話で Ctrl+C 割り込みできるので実行時間上限は不要。
    g_message = "timeout はバッチ専用です（-b のスクリプト全体の時間上限。CLI では --timeout <秒>）。TUI では Ctrl+C で割り込めます";
  } else {
    g_message = "不明なコマンド: " + cmd + "（:help でコマンド一覧）";
  }
}

// コマンド名の TAB 補完（最初の語のみ。引数部では何もしない）。
void completeCommand() {
  if (g_cmdline.find(' ') != std::string::npos) return;
  static const char* CMDS[] = {"attach", "detach", "run", "runroot", "runasroot", "launch", "restart", "rerun", "auto", "sym", "what", "whatis", "fnsize", "funcsize", "fsize", "quit", "p", "setmem", "memset", "wf", "rf", "restoretext", "rtext", "intel", "atandt", "baseoff", "baseon", "autocmd", "anchor", "nz", "nonzero", "dr", "dis", "libs", "syms", "uselib", "b", "bh", "tb", "tbh", "bl", "be", "bedit", "bd", "bt",
                               "w", "reg", "x", "map", "img", "seg", "help", "ann", "memo", "unann", "anns", "struct", "types", "scwatch", "scstop", "mouse"};
  std::vector<std::string> cands;
  for (const char* c : CMDS)
    if (std::string(c).rfind(g_cmdline, 0) == 0) cands.push_back(c); // 接頭辞一致
  if (cands.empty()) { g_message = "補完候補なし"; return; }
  if (cands.size() == 1) {
    g_cmdline = cands[0];
    if (cands[0] == "attach" || cands[0] == "sym" || cands[0] == "what" || cands[0] == "whatis") g_cmdline += " "; // 引数を取るものは空白を足す
    g_message.clear();
    return;
  }
  // 複数候補: 共通接頭辞まで伸ばし、候補を一覧表示
  std::string common = cands[0];
  for (size_t i = 1; i < cands.size(); i++) {
    size_t k = 0;
    while (k < common.size() && k < cands[i].size() && common[k] == cands[i][k]) k++;
    common.resize(k);
  }
  if (common.size() > g_cmdline.size()) g_cmdline = common;
  std::string list;
  for (auto& c : cands) { if (!list.empty()) list += " "; list += c; }
  g_message = "候補: " + list;
}

// 新しい停止のたびに表示状態を初期化（PC 追従・停止スレッド表示に戻す）。TUI 専用。
void resetViewOnStop() {
  g_disasmFollow = true; g_disasmTop = 0; g_disasmTrail.clear(); g_viewThread = 0; g_focus = Focus::Disasm; g_mainEsc = 0;
  auto ths = g_session.target().threads();
  g_threadSel = 0;
  for (int i = 0; i < (int)ths.size(); i++) if (ths[i] == g_session.stopThread()) { g_threadSel = i; break; }
}

// 逆アセンブル先頭を instrs 命令動かす（正=下/前方、負=上/後方）。
// 前方: 実デコードの境界を履歴へ積む（常に正確）。後方: 履歴を取り出して正確に戻し、
// 履歴を越える分だけ disasmBack で辿る。これで「前方 n → 後方 n」が必ず元に戻る。
void moveDisasm(int instrs) {
  uint64_t top = g_disasmFollow ? viewPc() : g_disasmTop;
  if (instrs > 0) {
    size_t need = (size_t)instrs * 15 + 16;
    std::vector<uint8_t> code(need, 0); size_t got = 0;
    g_session.target().readMemory(top, code.data(), need, &got);
    g_session.maskBreakpoints(top, code.data(), got);
    Disassembler dis(g_session.arch()); auto in = dis.disasm(code.data(), got, top, instrs + 1);
    int steps = std::min(instrs, (int)in.size() - 1);
    for (int i = 0; i < steps; i++) g_disasmTrail.push_back(in[i].address); // 通過した境界を記録
    if (steps > 0) top = in[steps].address;
  } else if (instrs < 0) {
    int k = -instrs;
    while (k > 0 && !g_disasmTrail.empty()) { top = g_disasmTrail.back(); g_disasmTrail.pop_back(); k--; }
    if (k > 0) top = disasmBack(top, k); // 履歴より上へ（新規領域）は前方整列で推定
  }
  g_disasmTop = top; g_disasmFollow = false;
}

// カーソルのすぐ次の命令アドレス（逆アセンブルで厳密に境界を取る。端なら同じ値）。
static uint64_t nextInsnAddr(uint64_t a) {
  uint8_t code[32] = {}; size_t got = 0;
  g_session.target().readMemory(a, code, sizeof(code), &got);
  g_session.maskBreakpoints(a, code, got);
  Disassembler dis(g_session.arch()); auto in = dis.disasm(code, got, a, 2);
  return (in.size() >= 2) ? in[1].address : a;
}

// drawDisassembly と同じ行割り当て（関数名ヘッダ / ソース行注釈を命令行の間に挿入）を
// 実際には描かずに数え、top から高さ height に収まる「最後に見える命令アドレス」を返す。
// 可視命令が無ければ 0。注釈行ぶん可視命令数が p.height より減るため、カーソル追従は
// この測定を使って「実際に描かれる範囲」を知る必要がある。drawDisassembly の該当ロジック
// （関数名ヘッダ / ソース行の挿入条件と break 条件）と必ず歩調を合わせること。
static uint64_t disasmLastVisible(uint64_t top, int height) {
  if (height <= 0) return 0;
  // drawDisassembly と同じ長さを読む（固定 512B だと背の高いペインで測定がずれる）。
  size_t need = (size_t)height * archInsnMaxLen(g_session.arch()) + 32;
  std::vector<uint8_t> code(need, 0); size_t got = 0;
  g_session.target().readMemory(top, code.data(), need, &got);
  g_session.maskBreakpoints(top, code.data(), got);
  Disassembler dis(g_session.arch());
  const Image* img = g_session.images().byAddress(top);
  auto insns = dis.disasm(code.data(), got, top, height);
  int y = 0; uint64_t last = 0;
  uint64_t lastFunc = 0; bool haveLast = false;
  std::string lastSrcFile; int lastSrcLine = -1;
  for (size_t i = 0; i < insns.size() && y < height; i++) {
    const Symbol* fn = img ? g_session.symbols().byAddress(*img, insns[i].address) : nullptr;
    if (fn && (!haveLast || lastFunc != fn->addr)) { y++; if (y >= height) break; } // 関数名ヘッダ
    haveLast = fn != nullptr; lastFunc = fn ? fn->addr : 0;
    SourceLoc loc;
    if (g_session.sourceLineFor(insns[i].address, loc) &&
        (loc.line != lastSrcLine || loc.file != lastSrcFile)) {
      lastSrcFile = loc.file; lastSrcLine = loc.line; y++; if (y >= height) break; // ソース行注釈
    }
    y++;                      // 命令行そのもの
    last = insns[i].address;  // ここまで描けた＝可視
  }
  return last;
}

// 選択カーソルが実際に描画される可視範囲に入るまで追従スクロールする。
// 枠内に注釈行（関数名ヘッダ / ソース行）が挟まると可視命令数が height より減るので、
// 「先頭を 1 命令送る」だけでは下端からはみ出したまま取り残されることがある
// （↓ を押し続けると数十行でカーソル ▸ が画面外に落ちて見失う不具合）。ここでは
// disasmLastVisible で実可視範囲を測りながら、カーソルが収まるまで送る。描画はしない
// （Terminal は差分描画せず直書きのため、ここで render すると多重描画でチラつく）。
void ensureCursorVisible() {
  if (!g_curAddr) return;
  int height = std::max(1, g_disasmHeight);
  for (int guard = 0; guard < height * 2 + 8; guard++) {
    uint64_t top = g_disasmFollow ? viewPc() : g_disasmTop;
    if (g_curAddr < top) { moveDisasm(-1); continue; }        // 上にはみ出し → 先頭を上へ
    uint64_t last = disasmLastVisible(top, height);
    if (last == 0 || g_curAddr <= last) break;                // 可視範囲に収まった
    moveDisasm(+1);                                           // 下にはみ出し → 先頭を下へ
  }
}

// base の直前命令の先頭（上移動の着地点）を求める。base が表示先頭より下にある間は、
// drawDisassembly と同じ起点（renderTop）から前方デコードして「次が base になる命令」を
// 返す。こうすると得られる境界は必ず描画と一致し ▸ が消えない。disasmBack のように手前の
// 任意バイトから後方推定しないので、関数/イメージ先頭付近で命令途中バイトに化けることもない。
// base が表示先頭（その上は画面外）の場合は 0 を返し、呼び出し側が「表示を 1 命令上へ送って
// 新しい先頭を選ぶ」フォールバックに回す（先頭は常に描画境界なので、非コード領域でも消えない）。
static uint64_t prevInsnAddr(uint64_t base) {
  uint64_t renderTop = g_disasmFollow ? viewPc() : g_disasmTop;
  if (!(renderTop && renderTop < base && base - renderTop <= (1u << 20)))
    return 0;                                             // 表示先頭 or 不明 → フォールバックへ
  size_t span = (size_t)(base - renderTop) + 16;
  std::vector<uint8_t> buf(span, 0); size_t got = 0;
  g_session.target().readMemory(renderTop, buf.data(), span, &got);
  g_session.maskBreakpoints(renderTop, buf.data(), got);
  Disassembler dis(g_session.arch());
  auto in = dis.disasm(buf.data(), got, renderTop, (int)span); // 1 命令≥1 バイトなので span で十分
  uint64_t prev = 0;
  for (size_t i = 0; i < in.size(); i++) {
    if (in[i].address == base) return prev ? prev : 0;    // base の直前命令
    if (in[i].address > base) break;                      // 跨いだ（通常起きない）
    prev = in[i].address;
  }
  return 0;
}

// 選択カーソルを 1 命令動かす（正=下/次、負=上/前）。枠外に出たら可視になるまで追従スクロール。
// 未選択(0)のときは現在 PC を起点に、押した方向へすぐ 1 命令動かす（1 回目の押下でカーソルが見える）。
void moveCursor(int dir) {
  uint64_t base = g_curAddr ? g_curAddr : viewPc();
  if (dir > 0) {                                          // 下: 次命令は前方デコードで厳密
    uint64_t nx = nextInsnAddr(base);
    if (nx == base) { if (!g_curAddr) g_curAddr = base; return; } // 末尾: 選択だけ
    g_curAddr = nx; ensureCursorVisible(); return;
  }
  // 上: 表示先頭より下にいるなら直前命令へ（描画起点から辿るので ▸ は必ず可視）
  uint64_t p = prevInsnAddr(base);
  if (p) { g_curAddr = p; ensureCursorVisible(); return; }
  // 表示先頭にいる（直前命令は画面外）: 表示を 1 命令上へ送り、新しい先頭を選択する。
  // 先頭は drawDisassembly が必ず境界として描くので、非コード領域でも ▸ は消えない。
  uint64_t beforeTop = g_disasmFollow ? viewPc() : g_disasmTop;
  moveDisasm(-1);
  if (g_disasmTop != beforeTop) { g_curAddr = g_disasmTop; return; } // 上へ送れた → 新先頭を選択
  // disasmBack が同期できなかった最後の保険: 上がまだ読めるなら最小刻み（arm64=4/x86=1）だけ
  // 強制的に上へ送る。非コード/データ境界でも ▸ が必ず動く（先頭は .byte 行として描かれる）。
  size_t step = archIsArm64(g_session.arch()) ? 4 : 1;
  uint8_t probe = 0;
  if (beforeTop >= step && g_session.target().readMemory(beforeTop - step, &probe, 1)) {
    g_disasmTop = beforeTop - step; g_disasmFollow = false; g_disasmTrail.clear();
    g_curAddr = g_disasmTop;
  } else if (!g_curAddr) {
    g_curAddr = base;                                       // これ以上上が無い → 現在位置を選択だけ
  }
}

// Ctrl+F / Ctrl+B: カーソルを 1 ページぶん上下へ動かす。
// 「表示を動かす」のではなく「カーソルを 1 ページ進めた結果として表示が送られる」。
// 動かした後はカーソルを表示先頭に置く（カーソル命令が最初にデコードされるので、ソース行や
// 関数名ヘッダが挟まる小さなペインでも必ず画面内に残る）。stale な前フレーム情報には依存しない。
void pageCursor(int dir) {
  int n = std::max(1, g_disasmHeight - 1);
  uint64_t a = g_curAddr ? g_curAddr : viewPc();
  for (int i = 0; i < n; i++) { uint64_t nx = dir > 0 ? nextInsnAddr(a) : disasmBack(a, 1); if (nx == a) break; a = nx; }
  g_curAddr = a;
  g_disasmTop = a; g_disasmFollow = false; g_disasmTrail.clear(); // カーソルを表示先頭に
}

// b キー: カーソル行（未選択なら PC）のブレイクを即時にトグル（有れば解除 / 無ければ SW ブレイク設定）。
// アドレス a のソフトブレイクをトグルする（設定⇔解除）。g_message を設定するだけで描画はしない。
void toggleBreakAt(uint64_t a) {
  const Breakpoint* ex = g_session.breaks().userAt(a);
  if (ex) {
    int id = ex->id; bool hw = ex->hw;
    if (g_session.breaks().removeId(id)) { if (hw) g_session.syncHwBreaks();
      char m[80]; snprintf(m, sizeof(m), "#%d ブレイク解除 0x%llx", id, (unsigned long long)a); g_message = m; }
    else g_message = "解除に失敗";
  } else {
    const Breakpoint* bp = g_session.breaks().add(a);
    if (bp) { std::string w = g_session.describe(a);
      char m[96]; snprintf(m, sizeof(m), "#%d ブレイク設定 0x%llx", bp->id, (unsigned long long)a);
      g_message = std::string(m) + (w.empty() ? "" : ("  " + w)); }
    else g_message = "ブレイク設定失敗（メモリに書けない？）";
  }
}

void toggleBreakAtCursor() {
  uint64_t a = g_curAddr ? g_curAddr : viewPc();
  toggleBreakAt(a);
  render();
}

// t キー: カーソル行（未選択なら PC）に一度きり（one-shot）ソフトブレイクを張る。
// 既にブレイクがあれば解除（b キーと同じトグル感）。命中して停止を見せたら自動削除される。
void toggleOneshotAtCursor() {
  uint64_t a = g_curAddr ? g_curAddr : viewPc();
  const Breakpoint* ex = g_session.breaks().userAt(a);
  if (ex) {
    int id = ex->id; bool hw = ex->hw;
    if (g_session.breaks().removeId(id)) { if (hw) g_session.syncHwBreaks();
      char m[80]; snprintf(m, sizeof(m), "#%d ブレイク解除 0x%llx", id, (unsigned long long)a); g_message = m; }
    else g_message = "解除に失敗";
  } else {
    const Breakpoint* bp = g_session.breaks().add(a, /*oneshot=*/true);
    if (bp) { std::string w = g_session.describe(a);
      char m[96]; snprintf(m, sizeof(m), "#%d 一度きりブレイク設定 0x%llx", bp->id, (unsigned long long)a);
      g_message = std::string(m) + (w.empty() ? "" : ("  " + w)); }
    else g_message = "ブレイク設定失敗（メモリに書けない？）";
  }
  render();
}

// そのイメージ（バイナリ／dylib）のオフセットを 16 進で表すのに要る桁数。
// __TEXT の静的先頭（vmaddr）を基準に、全セグメントの終端（vmaddr+vmsize）の最大まで
// を「イメージのサイズ」とみなし、その最大オフセットを表せる桁数を返す（最低 1）。
// Mach-O の値だけで決まるのでアーキ非依存。
int imageHexDigits(const Image& im) {
  uint64_t base = im.loadAddr - im.slide; // __TEXT vmaddr（静的）
  uint64_t end = im.textSize;             // 最低でも __TEXT 分
  for (const auto& s : im.segments) {
    if (s.vmaddr < base) continue;        // __PAGEZERO など基準より前は無視
    uint64_t e = (s.vmaddr - base) + s.vmsize;
    if (e > end) end = e;
  }
  uint64_t maxOff = end ? end - 1 : 0;
  int d = 0; do { d++; maxOff >>= 4; } while (maxOff);
  return d;
}

// m キー: カーソル行（未選択なら PC）にユーザシンボル（注釈）を即時登録する。
//  - 未登録なら func<0詰16進オフセット>（桁数はイメージサイズから算出）で名前を付けて保存。
//    以降 :b <名前> / 式で引け、逆アセンブル・バックトレースにも出て、永続化＆自動再読込される。
//  - 既に登録済みなら、名前／メモを編集できるよう :ann コマンドをプリフィルして入力モードへ入る。
void annotateAtCursor() {
  if (g_state != UiState::Stopped || !g_session.isAttached()) return;
  uint64_t a = g_curAddr ? g_curAddr : viewPc();
  const Image* im = g_session.images().byAddress(a);
  if (!im) { g_message = "そのアドレスはどのイメージにも入っていません"; render(); return; }
  if (Annotations::pathFor(*im).empty()) {
    g_message = "このイメージは UUID が無く注釈を保存できません: " + im->name; render(); return;
  }
  g_session.annotations().refresh(*im); // 外部編集を取り込んでから判定
  if (const Annot* ex = g_session.annotations().atExact(*im, a)) {
    // 既存 → 編集。:ann <0xaddr>,<名前>,<メモ> をプリフィルして入力行で直せるようにする。
    char ab[32]; snprintf(ab, sizeof(ab), "0x%llx", (unsigned long long)a);
    std::string line = "ann " + std::string(ab) + "," + ex->name;
    if (!ex->memo.empty()) line += "," + ex->memo; // メモは3番目（空なら付けない）
    g_cmdMode = true; g_cmdline = line; g_cmdCursor = (int)g_cmdline.size(); g_message.clear(); render();
    return;
  }
  // 新規 → func<0詰16進オフセット> を自動命名して登録。
  uint64_t off = a - im->loadAddr;        // イメージ先頭（__TEXT）からのオフセット
  int digits = imageHexDigits(*im);
  char nm[40]; snprintf(nm, sizeof(nm), "func%0*llx", digits, (unsigned long long)off);
  std::string err;
  if (!g_session.annotations().setName(*im, a, nm, err)) { g_message = "シンボル登録できません: " + err; render(); return; }
  char buf[220];
  snprintf(buf, sizeof(buf), "シンボル登録: %s  (0x%llx = %s+0x%llx)  → %s  ／ もう一度 m で編集",
           nm, (unsigned long long)a, im->name.c_str(), (unsigned long long)off,
           Annotations::pathFor(*im).c_str());
  g_message = buf;
  render();
}
// スレッド選択を動かし、表示中スレッドを切り替える（dir=+1 下 / -1 上）。
// 注: task_threads() の並びは呼び出しごとに変わりうるので、索引ではなく「現在の表示スレッドを
//     一覧内で探して隣へ」で辿る（tid 基準）。表示順の安定のため tid でソートする。
void selectThread(int dir) {
  auto ths = g_session.target().threads();
  if (ths.empty()) return;
  std::sort(ths.begin(), ths.end());
  thread_act_t cur = g_viewThread ? g_viewThread : g_session.stopThread();
  int idx = 0;
  for (int i = 0; i < (int)ths.size(); i++) if (ths[i] == cur) { idx = i; break; }
  idx += dir;
  if (idx < 0) idx = 0;
  if (idx >= (int)ths.size()) idx = (int)ths.size() - 1;
  g_viewThread = ths[idx]; g_threadSel = idx; // 表示を切替（レジスタ/逆アセンブル/bt が追従）
  g_disasmFollow = true; g_disasmTrail.clear(); g_curAddr = 0; // 切替直後は新スレッドの PC へ追従
}

// ----- マウス処理 -----
// 左ドラッグ=テキスト選択（反転ハイライト＋解放でコピー）。移動を伴わない左クリック=逆アセンブル行へ
// カーソル移動、ダブルクリック=その行のブレイクをトグル。ホイール=逆アセンブル枠スクロール。
// 座標 (mx,my) は 1 始まり。SGR の button: bit5(0x20)=移動中, bit6(0x40)=ホイール, 下位2bit=種別。
//
// 停止中でなくても選択・コピーはできる（実行中やオーバレイ表示中の画面もコピーしたいので）。
// クリックによるカーソル移動／トグルは従来どおり停止中かつ逆アセンブル枠内のみ。

// SGR マウスの修飾ビット（ボタンコードに乗る）。Command(⌘) は端末が横取りするので来ない。
enum { MOD_SHIFT = 4, MOD_ALT = 8, MOD_CTRL = 16 };

// 移動を伴わない左クリックの本体。
//   無修飾     : カーソル移動（ダブルクリックでその行にブレイクをトグル）
//   Option+click: その行のシンボル（call 行なら呼び出し先、なければ行自身）の逆アセンブルへジャンプ
//   Shift+click : そのシンボルにブレイクを設定/解除
void onDisasmClick(int mx, int my, int mods) {
  if (g_state != UiState::Stopped || !g_session.isAttached()) return;
  if (g_focus != Focus::Disasm) g_focus = Focus::Disasm;      // クリックで逆アセンブルへフォーカス
  if (g_disasmColL < 0 || mx < g_disasmColL + 1 || mx > g_disasmColR) { render(); return; } // 枠外
  const VisInsn* vi = nullptr;
  for (auto& v : g_visInsns) if (v.row == my - 1) { vi = &v; break; }
  if (!vi) { render(); return; }                               // 命令行でない行（見出し/ソース/空白）
  // 対象アドレス: call 行なら呼び出し先シンボル、なければ行自身。
  uint64_t symAddr = vi->hasCall ? vi->callTarget : vi->addr;

  if (mods & MOD_ALT) {                                         // Option+click: シンボルへジャンプ
    g_disasmTop = symAddr; g_disasmFollow = false; g_disasmTrail.clear();
    g_curAddr = symAddr;
    std::string w = g_session.describe(symAddr);
    g_message = "ジャンプ: " + (w.empty() ? "0x" : w);
    render(); return;
  }
  if (mods & MOD_SHIFT) {                                       // Shift+click: シンボルにブレイクをトグル
    g_curAddr = symAddr; toggleBreakAtCursor();                // 内部で render
    return;
  }
  // 無修飾（Ctrl 等も含む）: カーソル移動＋ダブルクリックでその行にトグル。
  g_curAddr = vi->addr;
  static auto last = std::chrono::steady_clock::now() - std::chrono::hours(1);
  static int lastMy = -1;
  auto now = std::chrono::steady_clock::now();
  bool dbl = (my == lastMy) &&
             std::chrono::duration_cast<std::chrono::milliseconds>(now - last).count() < 400;
  last = now; lastMy = my;
  if (dbl) { lastMy = -1; toggleBreakAtCursor(); }             // ダブルクリック: トグル（内部で render）
  else render();                                               // シングルクリック: カーソル移動のみ
}

int g_mouseDownX = -1, g_mouseDownY = -1; // 直近の左押下位置（0 始まり）
int g_lastDragX = -1, g_lastDragY = -1;   // 直近に反映したドラッグ位置（同一セルなら再描画を省く）
int g_mouseDownMods = 0;                  // 左押下時の修飾キー（解放時に来ない端末もあるので控える）
bool g_mouseDragging = false;             // 押下後に移動があった＝選択中

void onMouse(int button, int mx, int my, bool press) {
  int x = mx - 1, y = my - 1;                          // 0 始まりへ
  bool wheel  = (button & 0x40) != 0;
  bool motion = (button & 0x20) != 0;
  int  btn    = button & 0x03;
  int  mods   = button & (MOD_SHIFT | MOD_ALT | MOD_CTRL); // bit2=Shift,3=Alt(Option),4=Ctrl

  if (wheel) {                                          // ホイール: 逆アセンブル枠を上下スクロール（停止中のみ）
    if (g_state != UiState::Stopped) return;
    if (g_disasmColL < 0 || mx < g_disasmColL + 1 || mx > g_disasmColR) return;
    moveDisasm((button & 1) ? +1 : -1); render(); return;
  }

  if (press && !motion && btn == 0) {                  // 左ボタン DOWN
    g_mouseDownX = x; g_mouseDownY = y; g_mouseDragging = false;
    g_lastDragX = g_lastDragY = -1; g_mouseDownMods = mods;
    if (g_term.hasSelection()) { g_term.clearSelection(); render(); } // 前回の選択を消す
    return;
  }
  if (press && motion && btn == 0) {                   // 左ドラッグ（移動）→ 選択
    if (x == g_lastDragX && y == g_lastDragY) return;  // 同一セル内の移動は無視（再描画を間引く）
    g_lastDragX = x; g_lastDragY = y;
    // 押下時に Option(⌥) を押していれば矩形選択。モードはドラッグ開始時に固定（途中で離してもよい）。
    if (!g_mouseDragging) {
      g_term.selStart(g_mouseDownX, g_mouseDownY, (g_mouseDownMods & MOD_ALT) != 0);
      g_mouseDragging = true;
    }
    g_term.selUpdate(x, y);
    render();                                           // base ＋ ハイライト重ね
    return;
  }
  if (!press && btn == 0) {                             // 左ボタン UP（解放）
    if (g_mouseDragging) {                              // ドラッグしていた → 選択確定＆コピー
      g_term.selUpdate(x, y);
      bool ok = g_term.copySelection();
      g_message = ok ? "選択をコピーしました（:mouse off で端末選択）" : "選択が空です";
      g_mouseDragging = false;
      render();
    } else {                                            // 移動なし → クリック操作（押下時の修飾キーで分岐）
      if (g_cmdMode && my == g_term.rows()) {           // コマンド入力行（最下行）クリック → その桁へテキストカーソル移動
        int idx = (mx - 1) - 1;                          // 0 始まり桁 x=mx-1。先頭桁は ":" なので cmdline[0] は x=1
        if (idx < 0) idx = 0;                            // 入力は ASCII のみ（1 文字=1 桁）なので桁=バイト添字
        if (idx > (int)g_cmdline.size()) idx = (int)g_cmdline.size();
        g_cmdCursor = idx; renderCmdline(); return;
      }
      onDisasmClick(mx, my, g_mouseDownMods | mods);
    }
    return;
  }
}

// ----- キー処理 -----
void onKey(int c) {
  // マウス選択のハイライトはキー操作で消す（内容が変わるとズレるため。各ハンドラの render が反映）。
  if (g_term.hasSelection()) g_term.clearSelection();
  // シンボル探索ジョブが進捗表示中なら ESC で中止（最優先。矢印キーの ESC 列より先に拾う）。
  if (g_jobRunning.load() && g_jobShowing.load() && c == 27) {
    g_jobCancel.store(true); g_message = "中止しています…"; render(); return;
  }
  if (g_pickerMode) { handlePickerKey(c); return; }
  if (g_bpEditMode) { handleBpEditorKey(c); return; }
  if (!g_output.empty()) { // オーバレイ（ページャ）: スクロール／ページ送り、ESC・q で閉じる
    int avail = std::max(1, g_term.rows() - 3);
    int maxTop = std::max(0, (int)g_output.size() - avail);
    auto closeOv = []() { g_output.clear(); g_outputTitle.clear(); g_xActive = false; g_symsActive = false;
                          g_symsAll.clear(); g_symsHits.clear(); g_symsLineSym.clear(); g_symsSymLine.clear(); g_symsSel = 0;
                          g_outputTop = 0; g_ovEsc = 0; };
    if (c == 27) { closeOv(); render(); return; }                                    // ESC 即閉じる
    // :syms の対話一覧: 文字入力＝その場で曖昧フィルタ、Tab＝並び替え、Ctrl+E＝独自定義の表示/除外、
    // 矢印/Ctrl+F/B＝選択移動、Enter＝選択シンボルにブレイク、ESC で閉じる。
    // 文字が絞り込みに吸われるので下の汎用キーより先に拾う。
    if (g_symsActive) {
      int nhit = (int)g_symsHits.size();
      if (c == '\t') { g_symsSort ^= 1; g_symsSel = 0; g_outputTop = 0; symsRebuild(); render(); return; } // Tab: 並び替え
      if (c == 5) { g_symsShowCustom = !g_symsShowCustom; g_symsSel = 0; g_outputTop = 0; symsRebuild(); render(); return; } // Ctrl+E
      if (c == 127 || c == 8) { if (!g_symsFilter.empty()) { g_symsFilter.pop_back(); g_symsSel = 0; g_outputTop = 0; symsRebuild(); } render(); return; } // BS
      if (c == 21) { if (!g_symsFilter.empty()) { g_symsFilter.clear(); g_symsSel = 0; g_outputTop = 0; symsRebuild(); } render(); return; } // Ctrl+U
      if (c == KEY_UP)   { if (nhit) { g_symsSel = std::max(0, g_symsSel - 1); symsEnsureVisible(avail); } render(); return; }
      if (c == KEY_DOWN) { if (nhit) { g_symsSel = std::min(nhit - 1, g_symsSel + 1); symsEnsureVisible(avail); } render(); return; }
      if (c == 6) { if (nhit) { g_symsSel = std::min(nhit - 1, g_symsSel + std::max(1, avail - 1)); symsEnsureVisible(avail); } render(); return; } // Ctrl+F: 1 ページ下
      if (c == 2) { if (nhit) { g_symsSel = std::max(0, g_symsSel - std::max(1, avail - 1)); symsEnsureVisible(avail); } render(); return; } // Ctrl+B: 1 ページ上
      if (c == '\r' || c == '\n') { // Enter: 選択シンボルのアドレスにブレイクをトグル
        if (nhit && g_symsSel >= 0 && g_symsSel < nhit) { toggleBreakAt(g_symsHits[g_symsSel]->addr); symsRebuild(); symsEnsureVisible(avail); }
        render(); return;
      }
      if (c == ':') { closeOv(); g_cmdMode = true; g_cmdline.clear(); g_cmdCursor = 0; g_message.clear(); render(); return; } // 閉じてコマンドへ
      if (c >= 0x20 && c < 0x7f) { g_symsFilter.push_back((char)c); g_symsSel = 0; g_outputTop = 0; symsRebuild(); render(); return; } // 絞り込みに追記
      return;                                                                               // その他は無視（閉じない）
    }
    // :x のアドレスナビ（16進/数値表示）: 矢印=1 行・Ctrl+F/B/Space=1 画面ぶん表示アドレスを前後。
    // 画面いっぱい表示だとバッファ内スクロールは無反応なので、ここでアドレス自体を動かして読み直す。
    if (g_xActive && g_xNavByAddr) {
      if (c == KEY_UP   || c == 'k') { xShowAt(g_xCurAddr - (uint64_t)g_xRowBytes);  render(); return; }
      if (c == KEY_DOWN || c == 'j') { xShowAt(g_xCurAddr + (uint64_t)g_xRowBytes);  render(); return; }
      if (c == 2 || c == 'b')        { xShowAt(g_xCurAddr - (uint64_t)g_xPageBytes); render(); return; } // Ctrl+B / b: 1 画面戻る
      if (c == 6 || c == ' ')        { xShowAt(g_xCurAddr + (uint64_t)g_xPageBytes); render(); return; } // Ctrl+F / Space: 1 画面進む
      if (c == '\r' || c == '\n')    { xShowAt(g_xCurAddr + (uint64_t)g_xPageBytes); render(); return; } // Enter: 次の画面
      // q / : / g / G は下の共通処理へ
    }
    if (c == KEY_UP)   { g_outputTop = std::max(0, g_outputTop - 1); render(); return; }
    if (c == KEY_DOWN) { g_outputTop = std::min(maxTop, g_outputTop + 1); render(); return; }
    if (c == 'q') { closeOv(); render(); return; }
    if (c == ':') { closeOv(); g_cmdMode = true; g_cmdline.clear(); g_cmdCursor = 0; g_message.clear(); render(); return; } // 閉じてコマンド入力へ
    if (c == '\r' || c == '\n') { if (g_xActive) xContinue(); else g_outputTop = std::min(maxTop, g_outputTop + avail); render(); return; }
    if (c == 'j') { g_outputTop = std::min(maxTop, g_outputTop + 1); render(); return; } // 1 行下
    if (c == 'k') { g_outputTop = std::max(0, g_outputTop - 1); render(); return; }      // 1 行上
    if (c == ' ' || c == 6) { g_outputTop = std::min(maxTop, g_outputTop + avail); render(); return; } // Space / Ctrl-F: 1 ページ下
    if (c == 'b' || c == 2) { g_outputTop = std::max(0, g_outputTop - avail); render(); return; }       // b / Ctrl-B: 1 ページ上
    if (c == 'g') { g_outputTop = 0; render(); return; }                               // 先頭
    if (c == 'G') { g_outputTop = maxTop; render(); return; }                           // 末尾
    return;                                                                            // その他は無視（閉じない）
  }
  if (g_cmdMode) {
    // Enter/ESC はモードを抜けて状態が変わり得るので全描画。それ以外（打鍵・BS・補完・カーソル移動）は
    // 最下行だけ更新して無関係なペインを触らない（＝入力中のチラつきを無くす）。
    // g_cmdCursor は g_cmdline 内の挿入位置（バイト添字）。入力は ASCII のみ（1 文字=1 バイト=1 桁）。
    int n = (int)g_cmdline.size();
    if (c == '\r' || c == '\n') { g_cmdMode = false; runCommand(g_cmdline); g_cmdline.clear(); g_cmdCursor = 0; render(); return; }
    if (c == 27) { g_cmdMode = false; g_cmdline.clear(); g_cmdCursor = 0; g_message.clear(); render(); return; } // ESC
    if (c == '\t') { completeCommand(); g_cmdCursor = (int)g_cmdline.size(); renderCmdline(); return; }          // TAB 補完（末尾へ）
    if (c == KEY_LEFT)  { if (g_cmdCursor > 0) g_cmdCursor--; renderCmdline(); return; }                          // ← 1 文字左へ
    if (c == KEY_RIGHT) { if (g_cmdCursor < n) g_cmdCursor++; renderCmdline(); return; }                          // → 1 文字右へ
    if (c == 1)  { g_cmdCursor = 0; renderCmdline(); return; }                                                    // Ctrl+A: 行頭へ
    if (c == 5)  { g_cmdCursor = n; renderCmdline(); return; }                                                    // Ctrl+E: 行末へ
    if (c == 127 || c == 8) { if (g_cmdCursor > 0) { g_cmdline.erase((size_t)g_cmdCursor - 1, 1); g_cmdCursor--; } g_message.clear(); renderCmdline(); return; } // BS: カーソル直前を削除
    if (c == 4)  { if (g_cmdCursor < n) g_cmdline.erase((size_t)g_cmdCursor, 1); g_message.clear(); renderCmdline(); return; } // Ctrl+D: カーソル位置の文字を削除
    if (c >= 0x20 && c < 0x7f) { g_cmdline.insert((size_t)g_cmdCursor, 1, (char)c); g_cmdCursor++; g_message.clear(); renderCmdline(); return; } // カーソル位置へ挿入
    renderCmdline();
    return;
  }

  // ブレイク中のナビゲーション: 矢印(ESC[A/B)・Tab(フォーカス切替)・Ctrl+F/Ctrl+B(ページ)。
  if (g_state == UiState::Stopped) {
    if (c == KEY_UP)   { (g_focus == Focus::Threads) ? selectThread(-1) : moveCursor(-1); render(); return; }
    if (c == KEY_DOWN) { (g_focus == Focus::Threads) ? selectThread(+1) : moveCursor(+1); render(); return; }
    if (c == '\t') { g_focus = (g_focus == Focus::Disasm) ? Focus::Threads : Focus::Disasm; render(); return; }
    if (c == 6 && g_focus == Focus::Disasm) { pageCursor(+1); render(); return; } // Ctrl+F
    if (c == 2 && g_focus == Focus::Disasm) { pageCursor(-1); render(); return; } // Ctrl+B
  }

  switch (c) {
    case ':': g_cmdMode = true; g_cmdline.clear(); g_cmdCursor = 0; g_message.clear(); render(); break;
    case 's': if (g_state == UiState::Stopped) { g_curAddr = 0; g_session.stepInto(); g_state = UiState::Running; render(); } break;
    case 'n': if (g_state == UiState::Stopped) { g_curAddr = 0; g_session.stepOver(); g_state = UiState::Running; render(); } break;
    case 'N': if (g_state == UiState::Stopped) { g_curAddr = 0; g_session.stepOverHw(); g_state = UiState::Running; render(); } break; // Shift+N: HW ブレイクで step-over
    case 'c':
      if (g_jobRunning.load()) { // シンボル探索中: いま cont すると張り終える前に走り去る → 予約
        if (g_state == UiState::Stopped) {
          g_resumeReserved = true;
          g_message = "c 予約: ブレイク設定の完了を待って再開します（成功時のみ。ESC で設定ごと中止）";
          render();
        }
        break;
      }
      if (g_state == UiState::Stopped) { g_curAddr = 0; g_session.cont(); g_state = UiState::Running; g_message.clear(); render(); }
      break;
    case 'b': if (g_state == UiState::Stopped && g_session.isAttached()) toggleBreakAtCursor(); break; // カーソル行のブレイクをトグル
    case 't': if (g_state == UiState::Stopped && g_session.isAttached()) toggleOneshotAtCursor(); break; // カーソル行に一度きりブレイク
    case 'm': if (g_state == UiState::Stopped && g_session.isAttached()) annotateAtCursor(); break;   // カーソル行に func<16進> シンボルを登録／編集
    case 'R': if (!g_launchArgs.empty()) doRestart(); break; // 対象を同じアドレスで起動し直す（ブレイク復元）
    case 'a': if (g_state == UiState::Stopped && g_session.isAttached()) { runCommand("auto"); render(); } break; // auto（既定=call/syscall/ret すべて）
    case 'w': saveBreakpoints(); break; // 現在のブレイクを永続化（次回 :run で自動復元。無操作終了では維持）
    case 'e': openBpEditor(); render(); break; // ブレイクポイント編集オーバレイを開く
    case 3:   // Ctrl+C
      if (g_autoMask) { g_autoMask = 0; g_message = "auto 中断"; render(); } // 実行中の step が次に止まる
      else if (g_state == UiState::Running) { g_session.interrupt(); }
      break;
    case 'q': g_session.detach(); g_term.leave(); std::exit(0); break;
    case 'l': g_layout = (g_layout + 1) % layout::COUNT; render(); break;
    case 'L': g_layout = (g_layout + layout::COUNT - 1) % layout::COUNT; render(); break;
    case '1': if (g_state == UiState::Stopped) { g_showReg = !g_showReg; render(); } break;
    case '2': if (g_state == UiState::Stopped) { g_showBt = !g_showBt; render(); } break;
    case '3': if (g_state == UiState::Stopped) { g_showTh = !g_showTh; render(); } break;
    case '0': if (g_state == UiState::Stopped) { g_showReg = g_showBt = g_showTh = true; render(); } break;
    default: break;
  }
}

// 停止イベントの共通処理（TUI メインループ・バッチの両方から呼ぶ）。
// auto 継続中なら自動で踏み続け、停止が確定したら状態とメッセージ（クラッシュ理由 / syscall 注記）を整える。
// 返り値: true=停止確定（呼び出し側が描画／出力する）, false=auto で自動継続した（まだ Running、次の停止を待つ）。
// スクリプト行（-s / -o / .ta2cmd 共通）の正規化。前後空白を除去し、行頭 '#'（＝行まるごと）と
// 行末（インライン）'#' コメント（直前が空白のとき。ただし '#<数字>' と語中 # は残す）を落とし、
// 先頭の ':' 綴りも許容する。実行すべきコマンドを返す。空行・コメントのみなら "" を返す＝スキップ。
std::string normalizeScriptLine(const std::string& raw) {
  size_t a = raw.find_first_not_of(" \t"); if (a == std::string::npos) return ""; // 空行
  size_t b = raw.find_last_not_of(" \t");
  std::string line = raw.substr(a, b - a + 1);
  if (line[0] == '#') return "";                 // 行頭コメント（行まるごと）
  for (size_t i = 1; i < line.size(); i++) {     // 行末（インライン）コメント
    if (line[i] != '#') continue;
    if (line[i - 1] != ' ' && line[i - 1] != '\t') continue;        // 直前が空白でなければ語中 # → 残す
    if (i + 1 < line.size() && line[i + 1] >= '0' && line[i + 1] <= '9') continue; // #<数字> → 残す（bd #3 等）
    size_t cut = line.find_last_not_of(" \t", i - 1);               // # 手前の空白も落とす
    line = (cut == std::string::npos) ? std::string() : line.substr(0, cut + 1);
    break;
  }
  if (line.empty()) return "";
  if (line[0] == ':') line = line.substr(1);     // TUI と同じ ':' 綴りも許容
  return line;
}

// ---- dylib ロード時の自動コマンド適用（命名規約: ~/Library/Application Support/ta2debug/commands/<UUID>.ta2cmd） ----
// dylib（やメイン実行ファイル）がロードされた直後、そのイメージ UUID のコマンドファイルがあれば、
// その各行を 1 行 1 コマンドとしてバッチ実行する（空行・# コメントは無視。= -s スクリプトと同じ扱い）。
// 注釈(.t2a)と同じく UUID 方式なので、dylib を移動・リネームしても追従する（ann/anns の保存先の隣）。
// 既定で自動（g_autocmd）。--no-autocmd / :autocmd off で無効化できる（宣言は冒頭の g_autocmd 群）。

// 現在ロード済みのイメージを走査し、未処理のものに UUID のコマンドファイル
// （~/Library/Application Support/ta2debug/commands/<UUID>.ta2cmd）があれば各行を適用する。
// 適用件数などの短い注記を g_message に足す。isAttached かつ g_autocmd のときだけ働く。
void applyImageLoadCommands() {
  if (!g_autocmd || g_autocmdRunning || !g_session.isAttached()) return;
  g_autocmdRunning = true;
  bool savedSync = g_forceSyncEval;
  g_forceSyncEval = true; // ロード時の内部停止中は b <sym> 等を同期で張り切ってから cont する（取りこぼし防止）
  for (const auto& im : g_session.images().images()) {
    std::string uid = uuidHexOf(im);
    if (uid.empty()) continue;                         // UUID 無し＝コマンドファイルを引けない
    if (!g_autocmdSeen.insert(uid).second) continue;   // 既に処理済み
    std::string cmdfile = Annotations::commandPathFor(im); // <commands>/<UUID>.ta2cmd
    if (cmdfile.empty()) continue;
    std::ifstream f(cmdfile);
    if (!f) continue;                                  // 規約ファイルが無い＝何もしない
    int ran = 0; std::string ln;
    while (std::getline(f, ln)) {
      std::string t = normalizeScriptLine(ln); // 空行・# コメント除去・: 綴り許容（-s スクリプトと同一規則）
      if (t.empty()) continue;
      runCommand(t);
      ran++;
    }
    std::string note = im.name + " の .ta2cmd: " + std::to_string(ran) + " 行適用";
    g_message += (g_message.empty() ? "" : "  ／ ") + note;
  }
  g_forceSyncEval = savedSync;
  g_autocmdRunning = false;
}

bool onStoppedEvent() {
  // 新スレッド生成の内部停止（_pthread_start フック命中）。画面には出さず、HW ブレイクを全スレッド
  // （生成直後の新スレッドを含む）へ貼り直してから即 cont する。デバッグレジスタはスレッド単位なので、
  // これで設定後に生まれたスレッドでも HW ブレイク/ウォッチが効く。見える停止は 0 回。
  if (g_session.stopIsThreadStart()) {
    g_session.syncHwBreaks(); // 全スレッドのデバッグレジスタへ現在の HW 集合を反映（新スレッド含む）
    g_session.cont();
    return false; // ユーザ停止ではない（呼び出し側は描画せず次の停止を待つ）
  }
  // dlopen 等でイメージが増減した内部停止。画面に出さず（止まって見せず）、イメージを更新し、
  // 新規ロードの保留/予約ブレイクを張り、<path>.ta2cmd を適用してから即 cont する。ロード直後＝
  // そのコードを実行する前に張る/適用するので初回呼び出しも捕まえる。TUI/バッチ共通の内部停止処理。
  if (g_session.stopIsImageLoad()) {
    g_session.refreshImages();
    applyPendingBreakpoints();
    applyPendingNameBreakpoints();
    g_state = UiState::Stopped;   // 対象は内部停止中。.ta2cmd が停止前提のコマンドでも動くように
    applyImageLoadCommands();
    g_session.cont();
    g_state = UiState::Running;
    return false; // ユーザ停止ではない
  }
  g_session.refreshImages();
  g_session.refreshAnnotations(); // ユーザ注釈を（外部編集を含め）読み直し、停止表示・BT に反映（条件2）
  refreshAnchor();                // アンカー式を再評価（$rdi 等のレジスタ参照を今停止の値へ追従）
  g_session.refineSyscallStopThread(); // syscall 停止キャッチポイントなら発火スレッドを確定（複数スレッド対応）
  g_session.warmSymbols(); // 初回停止でイメージが揃ったら裏でシンボルを先読み（idempotent）
  // dlopen 追従フックを設置（冪等。dyld 初期化後＝この停止で有効）。TUI は常に、バッチでも自動コマンド
  // （g_autocmd）が有効なら設置＝dylib ロード直後に .ta2cmd をそのコード実行前に適用できる。
  if (g_interactive || g_autocmd) g_session.ensureDyldNotifier();
  if (g_autoMask) {
    uint64_t pc = g_session.stopPc();
    bool crash = g_session.stopException() != 0;
    const Breakpoint* ub = g_session.breaks().userAt(pc);
    bool bpHit = ub && ub->enabled;
    InsnKind k = kindAtPc(pc);
    // ret 対象のときは、ret を介さない関数脱出（pop %rbp の次が ret でない＝末尾呼び出し等）でも止める。
    bool teardownTail = (g_autoMask & 4) && frameTeardownTailAt(pc);
    bool hit = (k == InsnKind::Call && (g_autoMask & 1)) ||
               (k == InsnKind::Syscall && (g_autoMask & 2)) ||
               (k == InsnKind::Return && (g_autoMask & 4)) ||
               teardownTail;
    if (!crash && !bpHit && !hit && ++g_autoSteps < kAutoMax) {
      g_session.stepInto(); g_state = UiState::Running; // まだ興味なし → さらに 1 命令
      return false;
    }
    int steps = (int)g_autoSteps; g_autoMask = 0; g_autoSteps = 0;
    if (!crash && !bpHit) {
      const char* kind = teardownTail ? "pop rbp(ret を介さない関数脱出)"
                       : k == InsnKind::Call ? "call" : k == InsnKind::Syscall ? "syscall"
                       : k == InsnKind::Return ? "ret" : "上限";
      char b[64]; snprintf(b, sizeof(b), "auto → %s で停止（%d 命令）", kind, steps);
      g_message = b;
    }
  }
  g_state = UiState::Stopped;
  // (A) 保険: 確定停止のたびに HW ブレイクを全スレッドへ貼り直す（_pthread_start を通らない GCD/
  // ワークキュー等のスレッドも、次に停止したこの時点で武装される）。HW が無ければ何もしない。
  // syncHwBreaks は停止中なら suspend せず全スレッドへ書くだけなので安い。
  if (g_session.breaks().hasAnyHw()) g_session.syncHwBreaks();
  if (g_session.stopException() != 0) // クラッシュ停止
    g_message = "⚠ " + g_session.stopReason() + "  — c で対象を通常終了（シグナルを本来のハンドラへ通す）";
  else {
    std::string reason = g_session.stopReason(); // syscall 停止キャッチポイントならその理由（他は空）
    std::string sc = g_session.syscallAtStop();   // syscall 直前なら呼び出し内容
    if (!reason.empty() && !sc.empty()) g_message = reason + "  → " + sc;
    else if (!reason.empty())           g_message = reason;
    else if (!sc.empty())               g_message = "→ syscall: " + sc;
    // call 直前で、文字列を引数にとる既知関数（dlsym/strcmp 等）なら引数の中身を併記。
    std::string ca = callAnnotationAt(g_session.stopPc(), g_session.stopState().data());
    if (!ca.empty()) g_message += (g_message.empty() ? "→ call: " : "  → ") + ca;
  }
  // 一度きり（tb/tbh）ブレイク命中なら、この停止を見せた上でその場で削除する（次の継続では止まらない）。
  if (g_session.stopException() == 0) {
    uint64_t pc = g_session.stopPc();
    const Breakpoint* ub = g_session.breaks().userAt(pc);
    if (ub && ub->oneshot && ub->enabled) {
      int id = ub->id; bool hw = ub->hw;
      if (g_session.breaks().removeId(id)) {
        if (hw) g_session.syncHwBreaks();
        g_message += std::string(g_message.empty() ? "" : "  ／ ") + "#" + std::to_string(id) + " は一度きり: 自動削除";
      }
    }
  }
  // 起動直後の確定停止（エントリ）で、保存ブレイクを一度だけ復元する（images が揃ったこの時点で）。
  if (g_restorePending) {
    g_restorePending = false;
    int n = restoreBreakpoints();
    if (n > 0) g_message += std::string(g_message.empty() ? "" : "  ／ ") + "保存ブレイク " + std::to_string(n) + " 件を復元";
    if (!g_pendingBp.empty())
      g_message += std::string(g_message.empty() ? "" : "  ／ ") + "うち " + std::to_string(g_pendingBp.size()) + " 件は未ロード（dlopen 後に自動復元）";
  }
  // dlopen 等で後からロードされたイメージの保留ブレイクを、イメージが揃ったこの停止で張り直す。
  int pend = applyPendingBreakpoints();
  if (pend > 0) g_message += std::string(g_message.empty() ? "" : "  ／ ") + "保存ブレイク " + std::to_string(pend) + " 件を復元（新規ロード）";
  // 名前で予約したブレイク（未ロードのライブラリのシンボル）も、イメージが増えたこの停止で張れたら張る。
  int pname = applyPendingNameBreakpoints();
  if (pname > 0) g_message += std::string(g_message.empty() ? "" : "  ／ ") + "予約ブレイク " + std::to_string(pname) + " 件をロードで設定";
  // 直近ロードされたイメージの <path>.ta2cmd を適用（バッチの確定停止・内部停止を使わない経路の保険）。
  applyImageLoadCommands();
  return true;
}

// ---- 非対話（バッチ）モード: AI やスクリプトからコマンド列で駆動する（lldb -b -o 相当） ----
// TUI・raw モードには入らず、1 コマンドずつ実行してプレーンテキストを stdout へ出す。

// ANSI エスケープ（色・反転）を除去。ヘルプ等 TUI 向け文字列をバッチで素のまま出すため。
std::string stripAnsi(const std::string& s) {
  std::string o; o.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    if (s[i] == '\x1b') { i++; if (i < s.size() && s[i] == '[') { i++; while (i < s.size() && !(s[i] >= '@' && s[i] <= '~')) i++; if (i < s.size()) i++; } }
    else o += s[i++];
  }
  return o;
}
void batchPrint(const std::string& s) { std::string t = stripAnsi(s); fwrite(t.data(), 1, t.size(), stdout); fputc('\n', stdout); fflush(stdout); }

// 参照コマンド（reg/x/img/bl…）の結果（g_output / g_message）を出す。
void batchPrintResults() {
  if (!g_outputTitle.empty()) batchPrint(g_outputTitle);
  for (auto& l : g_output) batchPrint(l);
  if (g_output.empty() && !g_message.empty()) batchPrint(g_message);
}

// 停止位置の要約 + バックトレースを出す。
void batchStopReport() {
  uint64_t pc = g_session.stopPc();
  std::string where = g_session.describe(pc);
  std::string head;
  if (where.empty()) { char b[32]; snprintf(b, sizeof(b), "0x%llx", (unsigned long long)pc); head = "stopped @ " + std::string(b); }
  else head = "stopped @ " + where;
  const Breakpoint* ub = g_session.breaks().userAt(pc);
  if (ub && ub->enabled) { char b[48]; snprintf(b, sizeof(b), "  [bp #%d, %lluhit]", ub->id, (unsigned long long)ub->hits); head += b; }
  int wid = g_session.lastWatchHit(); // ウォッチ命中（TUI ヘッダと同じ情報をバッチにも出す）
  if (wid >= 0)
    if (const Breakpoint* wb = g_session.breaks().byId(wid)) {
      char b[96]; snprintf(b, sizeof(b), "  [watch #%d, %lluhit @0x%llx]", wid, (unsigned long long)wb->hits, (unsigned long long)wb->addr);
      head += b;
    }
  batchPrint(head);
  SourceLoc loc;
  if (g_session.sourceLineFor(pc, loc)) { // dSYM の DWARF 行情報があれば
    std::string t = loc.text; size_t a0 = t.find_first_not_of(" \t"); if (a0 != std::string::npos) t = t.substr(a0); else t.clear();
    batchPrint("src: " + loc.file + ":" + std::to_string(loc.line) + (t.empty() ? "" : ("  " + t)));
  }
  if (!g_message.empty()) batchPrint(g_message); // クラッシュ理由 / syscall 注記 / auto 停止理由
  batchPrint("backtrace:");
  for (auto& l : computeBacktrace(false)) batchPrint("  " + l);
}

// 停止するはずのコマンド後、Stopped/TargetExited が来るまで待つ。exited=true で対象終了。
void batchWaitForStop(bool& exited) {
  exited = false;
  for (;;) {
    Event e;
    if (g_batchTimeoutArmed) {
      // タイマー作動中: 期限までだけ待つ。期限を過ぎてもまだ停止が来ない＝対象が走り
      // 続けている（意図しない無限ループの疑い）→ 強制的に割り込み停止して報告する。
      auto now = std::chrono::steady_clock::now();
      auto remain = std::chrono::duration_cast<std::chrono::milliseconds>(g_batchDeadline - now);
      if (remain.count() <= 0 || !g_queue.popFor(e, remain)) {
        if (g_state == UiState::Running && g_session.isAttached()) {
          g_session.interrupt();        // タスクを suspend し Stopped を積む（Ctrl+C 相当）
          for (;;) {                    // interrupt が積んだ停止（or 競合で来た終了）を確実に拾う
            Event se = g_queue.pop();
            if (se.kind == Event::Stopped) { onStoppedEvent(); break; }
            if (se.kind == Event::TargetExited) { g_session.detach(); g_state = UiState::Idle; exited = true; break; }
          }
        }
        g_batchTimedOut = true;
        return;
      }
    } else {
      e = g_queue.pop();
    }
    if (e.kind == Event::Stopped) { if (onStoppedEvent()) return; /* auto 継続中ならさらに待つ */ }
    else if (e.kind == Event::TargetExited) { g_session.detach(); g_state = UiState::Idle; exited = true; return; }
    // Key はバッチでは発生しない
  }
}

// バッチ用: dis [<式>] [個数] を逆アセンブルして g_output に入れる（baseoff 反映、x で続き）。
bool disToOutput(const std::string& arg) {
  if (!g_session.isAttached()) { g_message = "先に attach してください"; return false; }
  std::vector<std::string> toks; { std::string cur; for (char ch : arg) { if (ch==' ') { if(!cur.empty()){toks.push_back(cur);cur.clear();} } else cur.push_back(ch); } if(!cur.empty()) toks.push_back(cur); }
  uint64_t addr = 0; int count = 20;
  if (toks.empty()) {
    if (g_state != UiState::Stopped) { g_message = "使い方: dis <式> [個数]"; return false; }
    addr = g_session.stopPc();
  } else {
    Expression ex(g_session); ex.setRegState(viewRegSnapshot()); std::string eerr;
    if (!ex.eval(toks[0], addr, eerr)) { g_message = "式エラー: " + eerr; return false; }
    if (toks.size() > 1) { int n = (int)parseNum(toks[1]); if (n > 0) count = n; }
  }
  std::string spec = std::to_string(count) + "i";
  examineMemory(spec, addr);
  g_xSpec = spec;
  if (!g_output.empty()) { g_xHasLast = true; g_xActive = true; }
  return true;
}

// 各コマンド手前で、前のコマンド以降に非同期で届いた対象の「終了/停止」を取りこぼさず拾う。
// 終了/停止イベントは本来 batchWaitForStop が消費するが、待たないコマンド（reg/x/p/bt 等）の
// 後やコマンド間で対象が落ちた場合にも気づけるよう、ここでキューを浚って報告する。
// これにより「ブレイク設定ミスで c が素通り→対象が終了」したケースでも、その終了を見逃さない。
// 返り値 true のとき「onexit stop が有効で、対象が終了/クラッシュした」→ 呼び出し側はスクリプトを打ち切る。
bool drainBatchEvents() {
  bool abort = false;
  Event e;
  while (g_queue.tryPop(e)) {
    if (e.kind == Event::TargetExited) {
      if (g_session.isAttached()) g_session.detach();
      g_state = UiState::Idle;
      batchPrint("対象プロセスが終了しました");
      if (g_batchStopOnExit) abort = true;
    } else if (e.kind == Event::Stopped) {
      if (onStoppedEvent()) { // 自発停止（attach 走行中のブレイク命中・クラッシュなど）
        batchStopReport();
        if (g_batchStopOnExit && g_session.stopException() != 0) abort = true; // クラッシュ（例外）停止
      }
    }
    // JobDone/Progress/Resize/Mouse はバッチでは無視
  }
  return abort;
}

// 1 行を実行。false を返したら終了（quit）。
bool batchExec(const std::string& raw) {
  // まず、前コマンド以降に対象が終了/停止していないか拾う（取りこぼし防止）。
  // onexit stop が有効で終了/クラッシュを検知したら、ここで以降のコマンドを実行せず打ち切る。
  if (drainBatchEvents()) { batchPrint("onexit stop: 対象が終了/クラッシュしたため、以降のコマンドを実行せずスクリプトを終了します"); return false; }
  std::string line = normalizeScriptLine(raw); // 前後空白・#コメント(行頭/行末)除去・':' 綴り許容
  if (line.empty()) return true;               // 空行・コメントのみ

  std::string cmd = line, arg;
  size_t sp = line.find(' ');
  if (sp != std::string::npos) { cmd = line.substr(0, sp); arg = line.substr(sp + 1); }

  g_message.clear(); g_output.clear(); g_outputTitle.clear();
  fputs("ta2> ", stdout); batchPrint(line);

  if (cmd == "q" || cmd == "quit" || cmd == "exit") return false;

  bool willStop = false; // 停止を待つべきコマンドか
  if (cmd == "c" || cmd == "continue") {
    if (g_state == UiState::Stopped) { g_session.cont(); g_state = UiState::Running; willStop = true; }
    else if (g_state == UiState::Running) batchPrint("（停止していません。attach 後は走行中です。wait で停止/終了を待てます）");
    else batchPrint("（停止していません。先に run/attach してください）");
  } else if (cmd == "s" || cmd == "si" || cmd == "step" || cmd == "stepi") {
    if (g_state == UiState::Stopped) { g_session.stepInto(); g_state = UiState::Running; willStop = true; }
    else batchPrint("（停止していません）");
  } else if (cmd == "n" || cmd == "next") {
    if (g_state == UiState::Stopped) { g_session.stepOver(); g_state = UiState::Running; willStop = true; }
    else batchPrint("（停止していません）");
  } else if (cmd == "nh") { // HW ブレイクで step-over（call は戻り先に HW 一時ブレイクを置いて飛ばす）
    if (g_state == UiState::Stopped) { g_session.stepOverHw(); g_state = UiState::Running; willStop = true; }
    else batchPrint("（停止していません）");
  } else if (cmd == "where" || cmd == "backtrace" || cmd == "frames") {
    if (g_state == UiState::Stopped) { batchPrint("backtrace:"); for (auto& l : computeBacktrace(false)) batchPrint("  " + l); }
    else batchPrint("（停止していません）");
  } else if (cmd == "dis" || cmd == "disas" || cmd == "disassemble") {
    // バッチにはペインが無いので、逆アセンブルをテキスト出力する（x/Ni 相当）。
    if (disToOutput(arg)) batchPrintResults(); else if (!g_message.empty()) batchPrint(g_message);
  } else if (cmd == "onexit") { // バッチ専用: 対象の終了/クラッシュでスクリプトを打ち切るか
    if (arg.empty())
      batchPrint(std::string("onexit = ") + (g_batchStopOnExit
        ? "stop（対象が終了/クラッシュしたらスクリプトを打ち切る）"
        : "continue（既定: 打ち切らず続行）"));
    else if (arg == "stop" || arg == "abort" || arg == "halt") { g_batchStopOnExit = true;  batchPrint("onexit = stop（対象が終了/クラッシュしたらスクリプトを打ち切る）"); }
    else if (arg == "continue" || arg == "go" || arg == "off" || arg == "ignore") { g_batchStopOnExit = false; batchPrint("onexit = continue（打ち切らず続行）"); }
    else batchPrint("使い方: onexit stop|continue  （引数なしで現在値を表示）");
  } else if (cmd == "timeout") { // バッチ専用: スクリプト全体の実行時間上限（無限ループの安全弁）
    if (arg.empty()) {
      if (g_batchTimeoutMs <= 0) batchPrint("timeout = off（無制限）");
      else {
        char b[112];
        if (g_batchTimeoutArmed) {
          double remain = std::chrono::duration_cast<std::chrono::milliseconds>(g_batchDeadline - std::chrono::steady_clock::now()).count() / 1000.0;
          if (remain < 0) remain = 0;
          snprintf(b, sizeof(b), "timeout = %g 秒（残り %g 秒）", g_batchTimeoutMs / 1000.0, remain);
        } else snprintf(b, sizeof(b), "timeout = %g 秒（未起動）", g_batchTimeoutMs / 1000.0);
        batchPrint(b);
      }
    } else if (arg == "off" || arg == "0" || arg == "none") {
      g_batchTimeoutMs = 0; g_batchTimeoutArmed = false; batchPrint("timeout = off（無制限）");
    } else {
      char* end = nullptr; double sec = strtod(arg.c_str(), &end);
      if (end == arg.c_str() || sec <= 0) batchPrint("使い方: timeout <秒>|off  （引数なしで現在値を表示。この行から計時開始）");
      else {
        g_batchTimeoutMs = (long)(sec * 1000.0 + 0.5);
        batchArmTimeout();
        char b[128]; snprintf(b, sizeof(b), "timeout = %g 秒（この行から計時。超過したら対象を強制停止しスクリプトを打ち切る）", sec);
        batchPrint(b);
      }
    }
  } else if (cmd == "wait") {
    if (g_state == UiState::Running) willStop = true;
    else batchPrint("（実行中ではありません）");
  } else {
    runCommand(line);                 // attach/run/auto/detach/b/bh/w/bl/bd/bt/sym/reg/x/img/seg/help は共通
    batchPrintResults();
    // run/runroot と restart はエントリで、auto は指定イベントで止まる。バッチでは次コマンドの前に
    // その停止を同期的に待つ（restart も run と同様に扱い、直後の c 等が「停止していません」にならないように）。
    bool isRun = (cmd == "run" || cmd == "launch" || cmd == "runroot" || cmd == "runasroot"
                  || cmd == "restart" || cmd == "rerun");
    bool execCmd = (isRun || cmd == "auto");
    if (execCmd && g_state == UiState::Running) willStop = true;          // エントリ停止 / auto 停止を待つ
    else if (isRun && g_state == UiState::Stopped) { g_message.clear(); batchStopReport(); } // 同期的に停止済み
  }

  if (willStop) {
    bool exited = false;
    g_message.clear(); // コマンド結果の残りを停止レポートに混ぜない（理由は onStoppedEvent が設定する）
    batchWaitForStop(exited);
    if (g_batchTimedOut) { // タイマー超過: 意図しない無限ループの疑い。現在位置を見せて打ち切る。
      char b[144]; snprintf(b, sizeof(b), "⏱ timeout: 制限時間 %g 秒を超過（意図しない無限ループの疑い）。対象を強制停止しました", g_batchTimeoutMs / 1000.0);
      batchPrint(b);
      if (exited) batchPrint("（強制停止前に対象が終了していました）");
      else if (g_state == UiState::Stopped) batchStopReport(); // どこで回っていたか（PC/バックトレース）
      batchPrint("timeout: 制限時間超過のため、以降のコマンドを実行せずスクリプトを終了します（終了コード 124）");
      return false;
    }
    if (exited) batchPrint("対象プロセスが終了しました");
    else batchStopReport();
    // onexit stop: この継続/ステップの結果、対象が終了 or クラッシュ（例外停止）したら打ち切る。
    bool crashed = !exited && g_session.stopException() != 0;
    if (g_batchStopOnExit && (exited || crashed)) {
      batchPrint(exited
        ? "onexit stop: 対象が終了したため、以降のコマンドを実行せずスクリプトを終了します"
        : "onexit stop: 対象がクラッシュしたため、以降のコマンドを実行せずスクリプトを終了します");
      return false;
    }
  }
  return true;
}

int runBatch(const std::vector<std::string>& ocmds, const std::string& scriptPath,
             bool haveScript, const std::vector<std::string>& target) {
  g_interactive = false;              // バッチはイベントループが無い → シンボル式は同期評価する
  g_session.setWarmingEnabled(false); // バッチは一度きり。全ライブラリ先読みのオーバーヘッドを省く
  batchArmTimeout();                  // CLI --timeout 指定時はこの時点から計時（スクリプト全体の上限）
  std::vector<std::string> script;
  // 位置引数の対象（全数字=pid / それ以外=パス[+引数]）を先頭コマンドへ
  if (!target.empty()) {
    bool isPid = !target[0].empty();
    for (char ch : target[0]) if (ch < '0' || ch > '9') isPid = false;
    if (isPid) script.push_back("attach " + target[0]);
    // CLI の --root-child を自動生成コマンドにも反映（root 維持なら runroot）。
    else { std::string r = g_session.launchKeepRoot() ? "runroot" : "run"; for (auto& t : target) r += " " + t; script.push_back(r); }
  }
  for (auto& c : ocmds) script.push_back(c);
  if (haveScript) {
    FILE* f = (scriptPath == "-") ? stdin : fopen(scriptPath.c_str(), "r");
    if (!f) { fprintf(stderr, "スクリプトを開けない: %s\n", scriptPath.c_str()); return 1; }
    char buf[1024];
    while (fgets(buf, sizeof(buf), f)) { std::string l(buf); while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back(); script.push_back(l); }
    if (f != stdin) fclose(f);
  }
  bool fromStdin = ocmds.empty() && !haveScript; // -o も -s も無ければ標準入力をコマンド源に（パイプ駆動）

  for (auto& l : script) if (!batchExec(l)) { g_session.detach(); return g_batchTimedOut ? 124 : 0; }
  if (fromStdin) {
    char buf[1024];
    while (fgets(buf, sizeof(buf), stdin)) { std::string l(buf); while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back(); if (!batchExec(l)) break; }
  }
  g_session.detach();
  return g_batchTimedOut ? 124 : 0; // 124=タイムアウト打ち切り（GNU timeout 慣例）。意図しない無限ループの検知に使える
}

} // namespace

// バッチ使用法を表示（-h / 不正引数）。
void printUsage() {
  fputs(
    "ta2debug — macOS TUI/バッチ デバッガ（自作プログラム専用）\n"
    "使い方:\n"
    "  ta2debug [pid | パス [引数...]]           対話 TUI で起動\n"
    "  ta2debug -b [対象] -o \"cmd\" [-o ...]      非対話: -o のコマンドを順に実行\n"
    "  ta2debug -b [対象] -s スクリプト           非対話: ファイルの各行を実行（- で標準入力）\n"
    "  ta2debug -b [対象]                         非対話: 標準入力からコマンドを読む\n"
    "  （-o / -s があれば -b は省略可）\n"
    "  スクリプト/-o 内は '#' 以降を行コメントにできる（行頭でも行末でも可）。\n"
    "  ただし '#' の直後が数字のもの（bd #3 のブレイク番号・memo の #42 など）は残す。\n"
    "オプション:\n"
    "  -b (--batch)                              非対話（バッチ）モードで起動（-o / -s があれば省略可）\n"
    "  -o \"<cmd>\"                                バッチで実行するコマンド（複数指定可・指定順に実行）\n"
    "  -s <file|-> (--source)                    コマンドをファイル（- で標準入力）から 1 行ずつ読む\n"
    "  --root-child (--keep-root)                起動する子を降格せず root のまま走らせる\n"
    "                                            （既定は sudo 実行時に呼び出しユーザへ降格）\n"
    "  --stop-on-exit (--onexit-stop)            対象が意図せず終了/クラッシュしたらスクリプトを打ち切る\n"
    "                                            （既定は打ち切らず続行。スクリプト内 onexit stop と同じ）\n"
    "  --no-autocmd                              dylib ロード時の commands/<UUID>.ta2cmd 自動適用を無効化\n"
    "                                            （既定は自動 ON。実行中は :autocmd on|off で切替。保存先は\n"
    "                                             ~/Library/Application Support/ta2debug/commands/<UUID>.ta2cmd）\n"
    "  --timeout <秒> (-t <秒>)                  スクリプト全体の実行時間上限。超過したら対象を強制停止して\n"
    "                                            位置を報告し打ち切る（終了コード 124）。意図しない無限ループの安全弁\n"
    "                                            （スクリプト内 timeout <秒> と同じ。小数可）\n"
    "  -h (--help)                               この使い方を表示して終了（root 不要）\n"
    "バッチのコマンド（':' 接頭辞も可）:\n"
    "  run <パス>（runroot で root 維持）/attach <pid>/detach  c(継続) s(ステップイン) n(オーバ) wait(停止まで待つ)\n"
    "  where(バックトレース)  b/bh/w(ブレイク)  bl/bd/bt  reg [名]  x[/fmt] <式>  sym/what/img/seg  auto  help  q\n"
    "  onexit stop|continue                      対象の終了/クラッシュでスクリプトを打ち切る（stop）/続行（continue=既定）\n"
    "  timeout <秒>|off                          スクリプト全体の実行時間上限。超過で対象を強制停止し打ち切る（無限ループ安全弁）\n"
    "  停止すると位置・理由・syscall・バックトレースを自動表示。attach は走行継続なので wait で停止を待つ。\n",
    stdout);
}

int main(int argc, char** argv) {
  // 引数解析: -b/--batch, -o <cmd>（複数可）, -s/--source <file|->, --root-child/--keep-root,
  //          --stop-on-exit/--onexit-stop, -h/--help, 残りは対象(pid / パス[+引数])。
  //          printUsage() の「オプション」節と内容を一致させること（増減時は両方直す）。
  // （-h は root 不要にしたいので geteuid チェックより前に処理する）
  bool batch = false, haveScript = false, keepRootChild = false;
  std::string scriptPath;
  std::vector<std::string> ocmds, target;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    if (a == "-b" || a == "--batch") batch = true;
    else if (a == "-o") { if (i + 1 < argc) ocmds.push_back(argv[++i]); }
    else if (a == "-s" || a == "--source") { if (i + 1 < argc) { scriptPath = argv[++i]; haveScript = true; } }
    else if (a == "--root-child" || a == "--keep-root") keepRootChild = true; // 子を降格しない
    else if (a == "--stop-on-exit" || a == "--onexit-stop") g_batchStopOnExit = true; // バッチ: 対象の終了/クラッシュで打ち切る
    else if (a == "--no-autocmd") g_autocmd = false; // dylib ロード時の <path>.ta2cmd 自動適用を無効化
    else if (a == "--timeout" || a == "-t") { // バッチ: スクリプト全体の実行時間上限（秒）。意図しない無限ループの安全弁
      if (i + 1 < argc) { double sec = strtod(argv[++i], nullptr); if (sec > 0) g_batchTimeoutMs = (long)(sec * 1000.0 + 0.5); }
    }
    else if (a == "-h" || a == "--help") { printUsage(); return 0; }
    else target.push_back(a);
  }
  if (!ocmds.empty() || haveScript) batch = true; // -o/-s があれば非対話とみなす

  if (geteuid() != 0) { fprintf(stderr, "root 権限で実行してください\n"); return 1; }
  // 既定は起動する子を呼び出しユーザへ降格する。--root-child 指定時のみ root のまま走らせる。
  g_session.setLaunchKeepRoot(keepRootChild);
  if (batch) return runBatch(ocmds, scriptPath, haveScript, target);

  // ----- 対話 TUI -----
  g_term.enter();
  render();

  // 端末リサイズ(SIGWINCH)を self-pipe で受け、入力スレッドの poll で拾う。
  if (pipe(g_winchPipe) == 0) {
    fcntl(g_winchPipe[0], F_SETFL, O_NONBLOCK);
    fcntl(g_winchPipe[1], F_SETFL, O_NONBLOCK);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = onSigwinch;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART; // 他スレッドの read 等を EINTR で中断させない
    sigaction(SIGWINCH, &sa, nullptr);
  }

  // 入力スレッド: stdin（キー）と winch パイプ（リサイズ）を poll で同時に待ち、キューへ流す。
  // マウス列（SGR 1006: ESC [ < b ; x ; y M/m）はここで組み立てて Event::Mouse にする。それ以外の
  // バイトは従来どおり 1 バイトずつ Event::Key で流す（矢印キー等の既存の状態機械を壊さないため）。
  std::thread input([] {
    struct pollfd fds[2];
    fds[0].fd = STDIN_FILENO;  fds[0].events = POLLIN;
    fds[1].fd = g_winchPipe[0]; fds[1].events = POLLIN;
    int nfds = (g_winchPipe[0] >= 0) ? 2 : 1;
    int mstate = 0;          // 0=通常, 1=ESC, 2=ESC[, 3=マウス本体(ESC[<... 収集中)
    std::string mbuf;        // マウス本体の数字と ';'
    auto emitKey = [](int k) { Event e; e.kind = Event::Key; e.key = k; g_queue.push(e); };
    auto emitMouse = [](const std::string& body, bool pressDown) {
      int b = 0, x = 0, yy = 0;                               // body = "b;x;y"
      if (sscanf(body.c_str(), "%d;%d;%d", &b, &x, &yy) == 3) {
        Event e; e.kind = Event::Mouse; e.key = b; e.mx = x; e.my = yy; e.press = pressDown;
        g_queue.push(e);
      }
    };
    std::function<void(unsigned char)> feed = [&](unsigned char ch) {
      switch (mstate) {
        case 0: if (ch == 0x1b) mstate = 1; else emitKey(ch); return;
        case 1: if (ch == '[') { mstate = 2; return; }
                emitKey(0x1b); mstate = 0; feed(ch); return;  // ESC 単独 → そのまま流して再処理
        case 2: if (ch == '<') { mstate = 3; mbuf.clear(); return; } // SGR マウス開始
                mstate = 0; // 矢印は 1 つの合成コードに畳む（ハンドラは ESC 列を組み立てない＝ESC が遅れない）
                if (ch == 'A') { emitKey(KEY_UP); return; }
                if (ch == 'B') { emitKey(KEY_DOWN); return; }
                if (ch == 'C') { emitKey(KEY_RIGHT); return; }
                if (ch == 'D') { emitKey(KEY_LEFT); return; }
                emitKey(0x1b); emitKey('['); feed(ch); return; // その他 CSI は ESC [ を復元して再処理
        case 3: if (ch == 'M' || ch == 'm') { emitMouse(mbuf, ch == 'M'); mstate = 0; return; }
                if (mbuf.size() < 30) mbuf.push_back((char)ch);         // 数字 / ';'
                else mstate = 0;                                        // 異常に長い → 破棄
                return;
      }
    };
    for (;;) {
      // ESC を受けて続き（[…）を待っている間だけ短いタイムアウトにする。続きが来なければ ESC 単独と確定。
      // これをしないと「ESC 単独か矢印の先頭か」を次のバイトが来るまで判別できず、ESC の反応が遅れる。
      int timeout = (mstate == 1 || mstate == 2) ? 40 : -1;
      int pr = poll(fds, nfds, timeout);
      if (pr < 0) { if (errno == EINTR) continue; break; }
      if (pr == 0) { // タイムアウト: 続きが来なかった → 保留中の ESC（/ESC[）を単独キーとして確定
        if (mstate == 2) { emitKey(0x1b); emitKey('['); }
        else if (mstate == 1) emitKey(0x1b);
        mstate = 0;
        continue;
      }
      if (nfds == 2 && (fds[1].revents & POLLIN)) {            // リサイズ通知
        char buf[64]; while (read(g_winchPipe[0], buf, sizeof(buf)) > 0) {} // まとめて排出（coalesce）
        g_queue.push({Event::Resize, 0});
      }
      if (fds[0].revents & (POLLIN | POLLHUP)) {               // キー/マウス入力
        unsigned char buf[64];
        ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; i++) feed(buf[i]);
      }
    }
  });
  input.detach();

  // 位置引数: 全数字なら pid として attach、そうでなければパスとして起動（以降は対象への引数）
  if (!target.empty()) {
    bool isPid = !target[0].empty();
    for (char ch : target[0]) if (ch < '0' || ch > '9') isPid = false;
    if (isPid) runCommand("attach " + target[0]);
    else doLaunch(target);
  }
  render();

  for (;;) {
    Event e = g_queue.pop();
    if (e.kind == Event::Key) onKey(e.key);
    else if (e.kind == Event::Mouse) onMouse(e.key, e.mx, e.my, e.press); // クリック→カーソル移動 / ダブルクリック→トグル
    else if (e.kind == Event::Resize) { render(); } // 端末リサイズ → render が新サイズで全消去＋再描画
    else if (e.kind == Event::Progress) { render(); } // シンボル先読み・探索の進捗更新 → 再描画
    else if (e.kind == Event::JobDone) {              // 非同期シンボル探索の完了 → 結果を適用
      if (g_jobThread.joinable()) g_jobThread.join();
      g_jobRunning = false;
      g_jobShowing = false;
      g_jobBpOutcome = -1; // 既定: このジョブは bp 設置系でない（ラムダが 0/1 に上書きする）
      bool jobCancelled = (!g_jobOk && g_jobCancel.load());
      if (jobCancelled) {
        g_message = "中止しました"; // ユーザが ESC で打ち切った
      } else {
        auto apply = std::move(g_jobApply);
        if (apply) apply(g_jobOk, g_jobAddr, g_jobErr);
      }
      g_jobApply = nullptr;
      // c 予約の決着: 要求が成功し対象がまだ停止中なら再開。失敗/中止/脱落なら取消＋理由表示。
      if (g_resumeReserved) {
        g_resumeReserved = false;
        if (!g_session.isAttached())          g_message = "c 予約取消: 対象が終了しました";
        else if (g_state != UiState::Stopped) g_message = "c 予約取消: 停止状態が変わりました";
        else if (!g_jobOk || g_jobBpOutcome == 0) g_message = "c 予約取消（設定できず停止のまま）: " + g_message;
        else { g_curAddr = 0; g_session.cont(); g_state = UiState::Running; g_message = "ブレイク設定完了 → 再開しました"; }
      }
      render();
    }
    else if (e.kind == Event::Stopped) {
      if (onStoppedEvent()) { // 内部停止（イメージロード/新スレッド）や auto 継続中は false＝描画せず次の停止を待つ
        if (g_resumeReserved) { // 予約待ちの間に別の確定停止（non-stop の別スレッド等）→ 走らせず様子を見せる
          g_resumeReserved = false;
          g_message += (g_message.empty() ? "" : "  ") + std::string("(c 予約は新たな停止で取消)");
        }
        // 待ち状態に入ったので IME を半角へ戻す（次に押す「:」が全角「：」にならないように）。
        // ただしコマンド/メモ入力中（全角で打っている最中）は横取りしない。
        if (!g_cmdMode) g_term.imeToAscii();
        resetViewOnStop(); render();
      }
    }
    else if (e.kind == Event::TargetExited) {
      g_session.detach(); // 片付け（死んだ task への操作は無害に失敗する）
      g_state = UiState::Idle;
      g_message = "対象プロセスが終了しました（:attach で再アタッチできます）";
      render();
    }
  }
  return 0;
}
