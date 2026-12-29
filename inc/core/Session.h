#pragma once

// デバッグセッションの芯。Target + Breakpoints + ExceptionServer をまとめ、
// 「止まる／続ける／ステップ」の状態機械（Stepper 相当）を持つ。
// 例外スレッドで停止を検知したらメインへ Stopped イベントを送り、メインの resume 操作
// （cont/stepInto/stepOver/detach）を待って対象を再開する。対象は普段は動かし続ける。
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "core/Target.h"
#include "core/Breakpoints.h"
#include "core/ExceptionServer.h"
#include "core/ImageList.h"
#include "core/Symbols.h"
#include "core/Annotations.h"
#include "core/DtraceCatch.h"
#include "core/DwarfLines.h"
#include <unordered_map>
#include "app/EventQueue.h"
#include <deque>

namespace ta2 {

// 関数サイズ推定の結果（:fnsize）。先頭/末尾は実行時アドレス。size = end - start。
// 推定なので正確さは method/note に添える（厳密境界が取れた場合と、プロローグ走査で
// 近似した場合を区別する）。ok=false のときは note に理由。
struct FuncExtent {
  bool ok = false;
  uint64_t start = 0;      // 推定した関数先頭（実アドレス）
  uint64_t end = 0;        // 推定した関数末尾（最後の命令の次。末尾パディングは除外済み）
  uint64_t size = 0;       // end - start
  uint64_t rawEnd = 0;     // パディング除外前の境界（参考）
  std::string name;        // 先頭シンボル名（あれば）
  std::string image;       // 所属イメージ名
  std::string method;      // 推定根拠（"隣接シンボル差分" / "プロローグ走査" など）
  std::string note;        // 補足（パディング除外量、FPO 警告、失敗理由 など）
};

class Session {
public:
  explicit Session(EventQueue& queue)
    : queue_(queue), bps_(target_), images_(target_), symbols_(target_) {
    symbols_.setAnnotations(&annots_); // ユーザ注釈をシンボル解決に重ねる
  }
  ~Session();

  bool attach(pid_t pid, std::string& err);
  // バイナリを起動してデバッグ開始（START_SUSPENDED でエントリ手前で停止状態にする）。
  bool launch(const std::string& path, char* const argv[], std::string& err);
  void detach();
  // launch で起動する子の降格可否。既定は降格する（子を root で走らせない）。
  // root が必要なプログラムを起動する場合に true（root 維持）を指定する。
  void setLaunchKeepRoot(bool on) { target_.setLaunchKeepRoot(on); }
  bool launchKeepRoot() const { return target_.launchKeepRoot(); }
  bool isAttached() { return target_.isAttached(); }
  pid_t pid() { return target_.pid(); }

  // ブレイクポイント（ユーザ操作は Breakpoints 経由。アタッチ中のみ有効）
  Breakpoints& breaks() { return bps_; }
  // HW ブレイクの変更後に呼ぶ。全スレッドのデバッグレジスタへ現在の HW ブレイク集合を反映する
  // （実行中なら一瞬 suspend する）。SW ブレイクはメモリ側なのでこの呼び出しは不要。
  void syncHwBreaks();
  // 表示用: ブレイク命令バイトを元命令に見せる
  void maskBreakpoints(uint64_t base, uint8_t* buf, size_t len) { bps_.maskInto(base, buf, len); }

  // img の __TEXT セグメントの内容を、ディスク上の Mach-O ファイルから読み直してメモリへ書き戻す（復元）。
  // 実行時の自己書き換え・setmem 等による __TEXT 改変を元に戻す。復元後、範囲内のソフトブレイクは
  // 張り直して整合を保つ（アタッチ中のみ）。成功で復元バイト数、失敗で 0（err に理由）。
  size_t restoreTextSegment(const Image& img, std::string& err);

  // 実行中にメインから呼ぶ（Ctrl+C 相当）。対象を凍結して停止状態にし、Stopped を通知する。
  // 例外で止まったのではないので、再開は resume 決定を待つ例外スレッドではなくこちら側で行う。
  void interrupt();

  // 停止中にメインから呼ぶ（対象を再開する）
  void cont();
  void stepInto();
  void stepOver();    // call は戻り先にソフト一時ブレイク(INT3/BRK)を置いて飛ばす
  void stepOverHw();  // call は戻り先に HW 一時ブレイク(デバッグレジスタ)を置いて飛ばす（Shift+N）

  // 停止中にレジスタへ書き込む（スレッド状態を更新して対象へ反映）。停止中のみ・成功で true。
  bool setRegister(const std::string& name, uint64_t value);

  // ---- 疑似関数呼び出し（call コマンド） ----
  // 対象プロセス内で callee(args...) を呼び、戻り値を取る（lldb/gdb の call 相当）。
  // 停止中（例外停止。Ctrl+C 停止でないこと）のみ。引数は整数/ポインタで arch().callArgRegCount() 本まで。
  // 仕組み: 停止スレッドの全状態を保存 → 引数配置・PC=callee・戻り番地=スクラッチ RX ページの一時トラップ →
  // 対象スレッド以外を凍結（案A）→ 透過的に再開。戻り番地トラップ到達を onException が捕え、戻り値を読み・
  // 全状態を呼び出し前へ復元・凍結を解除して本メソッドへ返す（UI から見えば停止位置は不変）。
  // 戻り番地以外で止まった（callee 内クラッシュ／ユーザ bp 命中）場合は中断扱いで同様に安全に巻き戻す。
  struct CallOutcome {
    bool returned = false;   // true=正常にリターンした / false=中断（returnValue 無効）
    uint64_t returnValue = 0;// 整数/ポインタ戻り値（rax / x0）
    uint64_t stopPc = 0;     // 中断時に止まった PC（returned=false のとき）
  };
  bool callFunction(uint64_t callee, const std::vector<uint64_t>& args,
                    CallOutcome& out, std::string& err);

  // 停止状態の参照（Stopped イベント後、メインが描画に使う）
  bool stopped() { return stopped_.load(); }
  uint64_t stopPc() { return stopPc_; }
  int lastWatchHit() const { return lastWatchId_; } // 直近の停止がウォッチ命中ならその id、でなければ -1
  // 直近の停止が例外（クラッシュ）由来ならその種別（EXC_BAD_ACCESS 等）、通常停止なら 0。
  exception_type_t stopException() const { return stopExc_; }
  int64_t stopExcSubcode() const { return stopCode0_; }  // code[0]（BAD_ACCESS なら kern_return）
  uint64_t stopFaultAddress() const { return (uint64_t)stopCode1_; } // code[1]（BAD_ACCESS のフォルト先）
  // 停止理由を人間向けに整形。通常停止なら空文字。例: "EXC_BAD_ACCESS (KERN_INVALID_ADDRESS) @0x..."
  std::string stopReason() const;
  thread_act_t stopThread() { return stopThread_; }
  const std::vector<uint8_t>& stopState() { return stopState_; } // スレッド状態バッファ

  Target& target() { return target_; }
  Arch& arch() { return target_.arch(); }
  ImageList& images() { return images_; }
  Symbols& symbols() { return symbols_; }
  Annotations& annotations() { return annots_; }

  // ユーザ注釈ファイル（UUID 別）を、更新されていれば読み直す（条件2）。
  // 重い探索を別スレッドで走らせる前と、停止時などメインスレッドの境界で呼ぶ。
  // 読み込み済み全イメージを対象に安価に stat するだけ（変化が無ければ何もしない）。
  void refreshAnnotations() { for (const auto& im : images_.images()) annots_.refresh(im); }

  // 式でライブラリ名を省略したときに最初に探す既定ライブラリ（uselib）。
  void setDefaultLib(const std::string& name) { defaultLib_ = name; }
  const std::string& defaultLib() const { return defaultLib_; }
  // 既定ライブラリの Image（未設定／見つからなければ主実行ファイル）。
  const Image* defaultLibImage();
  // ライブラリ名省略時のシンボル／型解決で「先に探すイメージ」の優先順。上から:
  //   1. uselib で明示指定した既定ライブラリ（ユーザの明示選択）
  //   2. contextPc が指すイメージ（実行文脈。停止中のライブラリを優先。0 なら飛ばす）
  //   3. 主実行ファイル
  // 重複・nullptr は除く。これ以降は呼び出し側が全イメージ横断でフォールバックする。
  // 名前→アドレス（Expression）と型（findType）で同じ優先順を使うための共通ヘルパ。
  std::vector<const Image*> preferredImages(uint64_t contextPc);
  // 停止時などに一覧が変わっていれば読み直す（dlopen 追従）
  void refreshImages() { images_.refreshIfChanged(); }

  // dyld のイメージ通知フック（all_image_infos.notification）に内部ソフトブレイクを 1 本置く。
  // 以降 dlopen/dlclose のたびにそこへ内部停止が来る。停止中（タスク suspend 済み）に呼ぶこと。冪等。
  void ensureDyldNotifier();
  // 直近の停止が dyld のイメージ通知（dlopen 等）由来か。true ならメインは画面に出さず
  // イメージ更新＋保留ブレイク装着をして即 cont する（ユーザには止まって見えない）。
  bool stopIsImageLoad() const { return stopIsImageLoad_; }

  // pthread の新スレッド入口（_pthread_start）に内部ソフトブレイクを 1 本置く。HW ブレイク/ウォッチが
  // あるときだけ張る（デバッグレジスタはスレッド単位なので、設定後に生まれた新スレッドには自動では
  // 乗らない）。新スレッドがユーザ関数を実行する直前にここで内部停止が来るので、上位がその新スレッドへ
  // HW を貼り直してから即 cont できる。停止中（タスク suspend 済み）に呼ぶこと。冪等。
  void ensureThreadNotifier();
  // 直近の停止が _pthread_start 通知（新スレッド生成）由来か。true ならメインは画面に出さず
  // HW ブレイクを全スレッドへ貼り直して即 cont する（ユーザには止まって見えない）。
  bool stopIsThreadStart() const { return stopIsThreadStart_; }
  // アドレスを "image 0x.. func+0xNN"（無ければ "image 0x.." / 空）に整形（ステータス用）
  std::string describe(uint64_t addr);
  // アドレスの「正体」を推定して複数行で返す（:what）。イメージ内なら セグメント/セクション/
  // シンボル/vtable、イメージ外なら VM リージョンの保護と user_tag（スタック/ヒープ）＋スレッド
  // 突き合わせ、さらにポインタ先（関数ポインタ/vtable 候補）まで層構造で説明する。停止中に呼ぶ。
  std::vector<std::string> whatIs(uint64_t addr);
  // 関数サイズ（バイト数）の推定（:fnsize）。addr を含む関数の先頭/末尾/サイズを返す。
  // 先頭は直近シンボル、末尾は「隣接シンボル差分」と「次のフレーム構築プロローグまで走査」の
  // うち内側を採り、末尾パディング（nop/int3 等）を除外する。停止中（メモリ読取可）に呼ぶ。
  FuncExtent estimateFuncSize(uint64_t addr);
  // 関数名だけを短く（"func" / "func+0xNN"）。無ければイメージ名。call 先注記用。
  std::string symbolName(uint64_t addr);
  // 停止位置が syscall/svc 命令なら、これから呼ぶシステムコールを解析して
  // "write(1, 0x.., 14) \"hi\"" のように整形。ポインタ引数は参照先も表示。該当しなければ空。
  std::string syscallAtStop();

  // 停止位置が call 命令で、飛び先 target が文字列を引数にとる既知関数（dlsym/strcmp 等）なら、
  // 現在のレジスタから文字列引数を読んで "dlsym(0x.., \"foo\")" のように整形。該当しなければ空。
  // target は呼び出し側で解決済み（直値 call の飛び先、または間接 call の解決先）を渡す。
  std::string describeCallArgs(uint64_t target);

  // アドレスの推定解釈（停止中のみ）。現フレーム内なら $rbp±/$rsp+、シンボルなら <sym>+off、
  // PC と同じイメージ内なら current+off、別イメージなら <image>+off。どれにも当たらなければ空。
  // describeCallArgs（memcpy 等の引数）や syscall 表示（mach_msg バッファ等）のアドレス併記に共用。
  std::string describePtr(uint64_t addr);

  // 実行時アドレスのソース位置（dSYM の DWARF 行情報）。見つかれば true（out.text にソース行も）。
  bool sourceLineFor(uint64_t addr, SourceLoc& out);

  // ---- DWARF 型情報（構造体レイアウト等。-g ビルド／dSYM が要る） ----
  // 型名から型を引く。優先順は preferredImages(contextPc)（uselib→実行文脈→主実行ファイル）→
  // addrHint を含むイメージ→全イメージ横断。見つかれば型を返し owner に DwarfTypes を入れる。無ければ nullptr。
  // contextPc は実行文脈（表示中/停止スレッドの PC）。省略時は実行文脈を使わない。
  const DwType* findType(const std::string& name, const DwarfTypes*& owner, uint64_t addrHint = 0,
                         uint64_t contextPc = 0);
  // 型名の一覧（集約型/enum/typedef）。img 省略時は主実行ファイル。filter で部分一致（小文字化）。
  std::vector<std::string> typeNames(const Image* img, const std::string& filter);

  // ---- syscall 監視（libdtrace 相乗り。観測モード） ----
  // filter 空/"all" で全 syscall、"write" 等で特定。カーネル計測なので単一ステップ不要。
  // 発火ごとに名前別カウントを貯める（高頻度でも UI を溢れさせない集計方式）。要 attach。
  bool startSyscallWatch(const std::string& filter, std::string& err);
  void stopSyscallWatch();
  bool syscallWatchActive() const { return dtrace_.active(); }
  std::string syscallWatchFilter();
  uint64_t syscallWatchTotal() const { return scTotal_.load(); }
  // 名前→回数（表示用コピー）。回数の多い順に使うのは呼び出し側。
  std::vector<std::pair<std::string, uint64_t>> syscallWatchCounts();
  // 特定 syscall/トラップを名指し監視したときは引数・戻り値つきでトレースする（全件は集計のみ）。
  bool syscallWatchTraceMode() const { return scTraceMode_.load(); }
  // 直近のトレース行（"write(0x.., 3, 3) = 3 errno=0" など）を古い順でコピー。新しい順は呼び出し側で。
  std::vector<std::string> syscallWatchTrace();
  // 監視に使える syscall / Mach トラップ名の一覧（attach 不要・監視中でも可）。DtraceCatch へ委譲。
  static bool syscallNames(const std::string& filter, std::vector<std::string>& bsd,
                           std::vector<std::string>& mach, std::string& err) {
    return DtraceCatch::listNames(filter, bsd, mach, err);
  }

  // ---- syscall 停止キャッチポイント（Phase 2。libdtrace の stop() アクション） ----
  // filter は観測版と同じ書式（""/"all"/"<名前>"/"mach"/"mach:<名前>"）。マッチした
  // syscall/Mach トラップが発火した瞬間にカーネルが対象タスクを凍結し、デバッガは通常の
  // 停止として扱う（レジスタ/バックトレース/メモリを検査でき、cont で次の発火まで走る）。
  // 観測版と同じ dtrace ハンドルを使うので両者は排他（arm すると観測は解除、逆も同様）。要 attach。
  bool startSyscallStop(const std::string& filter, std::string& err);
  // 現在の dtrace 稼働が停止キャッチポイントか（観測モードなら false）。
  bool syscallStopMode() const { return scStop_.load(); }
  // 停止キャッチポイント停止後にメインスレッドから呼ぶ。捕捉した syscall/トラップ名と各スレッドの
  // PC シンボルを突き合わせ、発火スレッドへ stopThread_ を確定する（複数スレッド対象で正しい BT）。
  // シンボル解決を伴うため consumer スレッドではなくここ（メイン）で行う。停止中のみ有効。
  void refineSyscallStopThread();

  // ロード済み全イメージのシンボルをバックグラウンドで先読み・キャッシュする（一度だけ起動）。
  // UUID キャッシュ（Symbols）へ保存されるので次回以降は速い。detach 時に安全に停止する。
  void warmSymbols();
  // 先読みの有効/無効（バッチは一度きりなので無効化してオーバーヘッドを無くす）。
  void setWarmingEnabled(bool on) { warmingEnabled_ = on; }
  // シンボル先読みの進捗（表示用）。warming 中か / 済んだ数 / 総数。
  bool symbolsWarming() const { return warmActive_.load(); }
  int symbolsWarmedDone() const { return warmDone_.load(); }
  int symbolsWarmedTotal() const { return warmTotal_.load(); }

  // :what / describe 用の VM リージョン情報。指定アドレスを含むリージョンの範囲・保護・用途タグ。
  struct RegionInfo {
    bool ok = false;
    uint64_t base = 0, size = 0;
    int prot = 0;          // 現在保護（VM_PROT_READ|WRITE|EXECUTE）
    unsigned userTag = 0;  // VM_MEMORY_*（STACK / MALLOC 系 など）
    int shareMode = 0;     // SM_*（COW/PRIVATE/SHARED 等）
  };
  bool regionOf(uint64_t addr, RegionInfo& out); // addr を含むリージョンを取る（穴/未attach は false）

private:
  // 例外スレッドから呼ばれる
  kern_return_t onException(thread_act_t thread, exception_type_t exc,
                            const int64_t* codes, int codeCount);

  // dtrace の consumer スレッドから呼ばれる（停止キャッチポイント発火時）。
  // 既に kernel が対象を suspend 済みなので、それを計上に取り込んで通常停止へ合流させる。
  void onSyscallStopHit(const SyscallHit& h);
  // 捕捉名（"write" / "mach:<名前>"）に対し、その syscall/トラップを呼んでいるスレッドを
  // PC シンボルで探す（無ければ 0）。停止中・タスク凍結済みで呼ぶ。
  thread_act_t firingThreadFor(const std::string& caught);

  // resume 決定をセットして例外スレッドを起こす
  enum class Resume { None, Cont, Step, StepOver, StepOverHw, Detach, Call };
  void decide(Resume r);
  void resumeManual(Resume r); // Ctrl+C 停止からの再開（こちらのスレッドで applyResume）

  // 進行中の疑似呼び出し（call コマンド）。callFunction がセットし、onException の戻り番地トラップ到達／
  // 中断検知で resolvePendingCall が後始末して結果を埋め、callFunction を起こす。
  struct PendingCall {
    bool active = false;
    thread_act_t thread = 0;          // 呼び出しを走らせているスレッド（＝停止スレッド）
    uint64_t retTrap = 0;             // スクラッチ上の戻り番地トラップのアドレス
    size_t scratchSize = 0;           // スクラッチページのサイズ
    std::vector<uint8_t> saved;       // 呼び出し前の全スレッド状態（復元用）
    std::vector<thread_act_t> suspended; // 案A で凍結した他スレッド（復帰時に resume する）
    // 結果（resolvePendingCall が埋め、callFunction が読む）
    bool done = false;
    bool returned = false;
    uint64_t returnValue = 0;
    uint64_t interruptPc = 0;
  };
  PendingCall pendingCall_;
  std::mutex callMu_;                 // pendingCall_ の結果受け渡しを保護
  std::condition_variable callDoneCv_;// callFunction が呼び出し完了を待つ
  // onException 冒頭で呼ぶ。進行中の call があり、戻り番地トラップ到達／中断なら後始末して結果を埋め、
  // callFunction を起こす。true を返したら呼び出し側（onException）は「静かに再停止」する（停止イベントは出さない）。
  // ts は現在のスレッド状態（戻り値を復元前に読むのに使う）。
  bool resolvePendingCall(thread_act_t thread, exception_type_t exc, uint64_t pc,
                          const std::vector<uint8_t>& ts);

  EventQueue& queue_;
  Target target_;
  Breakpoints bps_;
  ExceptionServer es_;
  ImageList images_;
  Symbols symbols_;
  Annotations annots_; // ユーザ注釈（名前／メモ）。symbols_ に重ねる
  DtraceCatch dtrace_; // syscall 監視（libdtrace 相乗り。observe）
  std::mutex scMu_;    // scCounts_/scFilter_ を保護（consumer スレッドと共用）
  std::unordered_map<std::string, uint64_t> scCounts_; // syscall 名→回数（全件集計モード）
  std::deque<std::string> scTrace_;                    // 直近のトレース行（名指しトレースモード。scMu_ で保護）
  std::atomic<uint64_t> scTotal_{0};                   // 総発火数
  std::string scFilter_;                               // 監視対象（表示用）
  std::atomic<bool> scStop_{false};                    // 現在の dtrace 稼働が停止キャッチポイントか
  std::atomic<bool> scTraceMode_{false};               // 観測が引数つきトレースモードか（全件は集計）
  std::string defaultLib_; // uselib で設定する既定ライブラリ名（空＝主実行ファイル）
  // dSYM の DWARF 行情報（イメージ UUID でキャッシュ、遅延ロード）。
  std::unordered_map<std::string, DwarfLines> lineCache_;
  DwarfLines* linesForImage(const Image& img);

  std::mutex m_;
  std::condition_variable resumeCv_; // 例外スレッドが resume 決定を待つ
  std::condition_variable ackCv_;    // detach の完了をメインが待つ
  Resume decision_ = Resume::None;
  bool detachAck_ = false;

  std::atomic<bool> stopped_{false};
  bool manualStop_ = false; // Ctrl+C による停止（例外スレッドは待機していない）
  thread_act_t stopThread_ = 0;
  uint64_t stopPc_ = 0;
  std::vector<uint8_t> stopState_;

  // Stepper 状態（スレッド別）。非ストップのため複数スレッドが同時に単一ステップ中になり得る
  // （例: 新スレッド追従フック _pthread_start を多数スレッドがほぼ同時に踏む）。グローバル 1 組だと
  // 別スレッドの INT3 命中を自分のステップ完了と取り違え、rip を命令先頭へ戻さず命令途中から再開して
  // スタックを壊す。そこでステップ状態はスレッド単位で持つ。キーが在る＝そのスレッドが単一ステップ中。
  struct StepCtx {
    bool stopAfter = false;   // そのステップ後に停止するか（step=真, cont のまたぎ=偽）
    bool rearmValid = false;  // 次のトラップ後に張り直すソフトブレイク
    uint64_t rearmAddr = 0;
  };
  std::map<thread_act_t, StepCtx> stepping_;
  // ソフトブレイク番地ごとの「いま何スレッドがまたぎステップ中か」。非ストップで同じ番地
  // （特に新スレッド追従フック _pthread_start）を多数が同時にまたぐとき、先頭が外したバイトを
  // 誰かが途中で張り直すと、ステップ中の別スレッドがその INT3 を踏み、ステップ完了と取り違えて
  // 命令を 1 つ飛ばし（rsp が 8 ズレる）クラッシュする。そこで「最後のステッパが抜けるまで張り直さない」。
  std::map<uint64_t, int> stepOverCount_;
  // stepOver 等の一時ブレイク（複数同時・命中/別停止のどちらでも後始末する）。
  // 単一スロットだと、戻り先に着く前に別ブレイクで止まったり step-over を入れ子にすると
  // 前の一時ブレイクが孤児化していた。一覧で持ち、どの停止でも clearTemps() で全部外す。
  struct TempBp {
    uint64_t addr = 0;
    bool hw = false;    // true=HW 実行ブレイク（デバッグレジスタ） / false=ソフト(INT3/BRK)
    bool owned = false; // soft のとき、自分がこの番地に INT3 を張ったか（既存ユーザ bp を消さないため）
  };
  std::vector<TempBp> temps_;
  void addTemp(uint64_t addr, bool hw); // 一時ブレイクを 1 本置いて追跡（hw 不可なら soft へ）
  void clearTemps();                    // 追跡中の一時ブレイクを全部外して復帰（どの停止でも呼ぶ）
  bool isTempSoftAt(uint64_t addr) const; // addr に soft 一時ブレイクがあるか（命中判定用）
  std::set<int> hwRearmIds_;    // 次のトラップ後に反映を戻す HW ブレイク/ウォッチの id（またぎステップ中）
  int watchStepId_ = -1;        // arm64: ウォッチ命中後、再開時に 1 命令跨ぐべきウォッチの id（x86 は -1 のまま）
  int lastWatchId_ = -1;        // 直近の停止がウォッチ命中ならその id（表示用）
  exception_type_t stopExc_ = 0;// 直近の停止が例外由来ならその種別（0=通常のブレイク/ステップ停止）
  int64_t stopCode0_ = 0;       // 例外 code[0]（BAD_ACCESS なら kern_return の種別）
  int64_t stopCode1_ = 0;       // 例外 code[1]（BAD_ACCESS ならフォルトしたアドレス）
  bool stopIsSyscallCatch_ = false; // 直近の停止が syscall 停止キャッチポイント由来か（表示用）
  uint64_t dyldNotifyAddr_ = 0;     // dyld イメージ通知フックのアドレス（内部キャッチポイント）。0=未設置
  bool stopIsImageLoad_ = false;    // 直近の停止が dyld イメージ通知由来か（dlopen 等の内部停止）
  uint64_t threadNotifyAddr_ = 0;   // _pthread_start フックのアドレス（新スレッド追従用の内部キャッチポイント）。0=未設置
  bool stopIsThreadStart_ = false;  // 直近の停止が _pthread_start 通知由来か（新スレッド生成の内部停止）
  std::string scStopCaught_;        // そのとき発火した syscall/トラップ名（stopReason 用）

  // 全スレッドのデバッグレジスタへ HW ブレイク集合を書き込む（呼び出し側がタスク停止を保証する）
  void writeHwToThreads();
  // _pthread_start フックを外す（HW ブレイクが 0 本になったとき）。停止中に呼ぶこと。
  void removeThreadNotifier();
  // _pthread_start の実行時アドレスを解決（新スレッド入口。libsystem_pthread 優先）。0=不明。
  uint64_t resolvePthreadStart();
  // メイン実行ファイル（MH_EXECUTE）のエントリ点を実行時アドレスで返す（0=不明）。:run の初期停止用。
  uint64_t findEntryPoint();
  // ウォッチ命中か判定し、鳴ったウォッチ（無ければ nullptr）を返す。DR6 の発火ビットはクリアする。
  const Breakpoint* detectWatchHit(thread_act_t thread);
  // そのスレッドの HW 発火状態（x86:DR6）をクリアする。
  void clearHwHitOn(thread_act_t thread);
  void setStep(thread_act_t t, bool on); // Arch に委譲（x86:TF / arm64:SS）
  void applyResume(Resume r, thread_act_t thread);

  // 対象プロセスの終了監視（kqueue EVFILT_PROC/NOTE_EXIT）。終了したら TargetExited を通知。
  void startExitMonitor();
  void stopExitMonitor();
  std::thread monitor_;
  int monitorKq_ = -1;

  // シンボル先読み（warming）用のバックグラウンドスレッド。target 破棄前に必ず join する。
  void stopSymbolWarming();
  std::thread warmer_;
  std::atomic<bool> warmStop_{false};
  std::atomic<bool> warmStarted_{false};
  std::atomic<bool> warmingEnabled_{true}; // 先読みを行うか（バッチでは false）
  std::atomic<bool> warmActive_{false}; // 先読みスレッドが走行中か（表示用）
  std::atomic<int> warmDone_{0};         // 先読み済みイメージ数
  std::atomic<int> warmTotal_{0};        // 先読み対象の総数
};

} // namespace ta2
