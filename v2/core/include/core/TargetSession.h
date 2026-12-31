#pragma once

// L1 Core（ta2core）: 1 対象ぶんの部品の所有者。由来は v1 Session から Stepper / DyldNotifier /
// SyscallMonitor / SymbolWarmer / ExitMonitor / SyscallDecoder を切り出した「残り」
// （attach / launch / detach、findEntryPoint、describe、symbolName、sourceLineFor、defaultLib。
// 設計書 §4.2）。Target / Breakpoints / ImageList / Symbols / Annotations と上記の部品を束ね、
// 生成・破棄の順序（v1 Session::detach の順序）を守る。
//
// 上位（L2）とのつながりは SessionSink だけ（v1 は app/EventQueue を直接握っていた）:
//   - 停止は Stepper が sink.onRawStop で知らせ、上位は stepper().cont() 等で再開を決める。
//   - 終了は ExitMonitor → sink.onTargetExited、先読みの進捗は SymbolWarmer → sink.onWarmProgress。
// 「停止のたびに行う後処理」（refreshImages / refreshAnnotations / syscalls().refineStopThread /
// warmSymbols / dyld().ensure、dlopen 内部停止の即 cont、auto 継続）は呼び出し順ごと L2 の
// StopProcessor が持つ。ここはその材料を公開するところまで。
//
// 式評価の文脈（EvalContext）もここが実装する（v1 の Expression は Session& を直接見ていた）。
#include <cstdint>
#include <string>
#include <unordered_map>

#include "base/Msg.h"
#include "core/Annotations.h"
#include "core/Breakpoints.h"
#include "core/DwarfLines.h"
#include "core/DyldNotifier.h"
#include "core/ThreadNotifier.h"
#include "core/ExitMonitor.h"
#include "core/Expression.h"
#include "core/ImageList.h"
#include "core/SessionSink.h"
#include "core/Stepper.h"
#include "core/SymbolRef.h"
#include "core/SymbolWarmer.h"
#include "core/Symbols.h"
#include "core/SyscallDecoder.h"
#include "core/SyscallMonitor.h"
#include "platform/ExceptionServer.h"
#include "platform/Target.h"

namespace ta2 {

class TargetSession : public EvalContext {
public:
  // sink はこのオブジェクトより長生きすること。
  explicit TargetSession(SessionSink& sink);
  ~TargetSession() override;

  TargetSession(const TargetSession&) = delete;
  TargetSession& operator=(const TargetSession&) = delete;

  // ---- 対象の管理 ----
  bool attach(pid_t pid, Msg& err);
  // バイナリを起動してデバッグ開始（START_SUSPENDED で起動し、メイン実行ファイルのエントリ点で
  // 止める。エントリ不明なら dyld エントリで止める）。停止は sink.onRawStop で届く。
  bool launch(const std::string& path, char* const argv[], Msg& err, bool keepRoot = false);
  // 手放す。順序は v1 のまま: dtrace 停止 → 先読み停止 → 終了監視停止 → Stepper の後片付け
  // （例外スレッドへ Detach を渡して ack を待つ等）→ 例外ポート復元 → Target::detach。
  void detach();
  bool isAttached() { return target_.isAttached(); }
  pid_t pid() { return target_.pid(); }

  // ---- 部品 ----
  Target& target() { return target_; }
  Arch& arch() { return target_.arch(); }
  Breakpoints& breaks() { return bps_; }
  ImageList& images() { return images_; }
  Symbols& symbols() { return symbols_; }
  Annotations& annotations() { return annots_; }
  Stepper& stepper() { return stepper_; }
  DyldNotifier& dyld() { return dyld_; }
  SyscallMonitor& syscalls() { return scmon_; }
  SymbolWarmer& warmer() { return warmer_; }

  // HW ブレイクの変更後に呼ぶ（Stepper::syncHwBreaks へ委譲）。
  void syncHwBreaks() { stepper_.syncHwBreaks(); }
  // 表示用: ブレイク命令バイトを元命令に見せる
  void maskBreakpoints(uint64_t base, uint8_t* buf, size_t len) { bps_.maskInto(base, buf, len); }

  // img の __TEXT セグメント内容をディスク上の Mach-O ファイルから読み直してメモリへ書き戻す（復元）。
  // 実行時の自己書き換え・setmem 等による __TEXT 改変を元に戻す。復元後、範囲内のソフトブレイクは
  // 張り直して整合を保つ。成功で復元バイト数、失敗で 0（err に理由。英数字キー不要の素の文字列）。
  size_t restoreTextSegment(const Image& img, std::string& err);

  // ユーザ注釈ファイル（UUID 別）を、更新されていれば読み直す。重い探索を別スレッドで走らせる前と、
  // 停止時など状態を変えるスレッドの境界で呼ぶ。読み込み済み全イメージを安価に stat するだけ。
  void refreshAnnotations() { for (const auto& im : images_.images()) annots_.refresh(im); }
  // 停止時などに一覧が変わっていれば読み直す（dlopen 追従）。読み直したら true。
  bool refreshImages() { return images_.refreshIfChanged(); }

  // 式でライブラリ名を省略したときに最初に探す既定ライブラリ（uselib）。
  void setDefaultLib(const std::string& name) { defaultLib_ = name; }
  const std::string& defaultLib() const { return defaultLib_; }
  // 既定ライブラリの Image（未設定／見つからなければ主実行ファイル）。
  const Image* defaultLibImage();

  // アドレスの構造化記述（イメージ + オフセット + シンボル + メモ）。v1 の describe 文字列は
  // formatDescribe(describe(addr))、symbolName 文字列は formatSymbolName(...) で得られる。
  SymbolRef describe(uint64_t addr);
  // 関数名だけを短く（"func" / "func+0xNN" / "name [stub]"。無ければイメージ名）。call 先注記用。
  std::string symbolName(uint64_t addr);

  // 停止位置が syscall/svc 命令なら、これから呼ぶシステムコールを解析して out に入れ true。
  // 停止中でない・該当しないなら false。
  bool syscallAtStop(SyscallCall& out);

  // 飛び先 target が「文字列を引数にとる既知関数（dlsym/strcmp/getenv 等）」または objc_msgSend 系なら、
  // 停止中のレジスタから引数を読んで "dlsym(0x.., \"foo\")" / "objc_msgSend  +[NSString length]" の
  // ように整形して返す。該当しなければ空文字。停止中のみ有効。
  std::string describeCallArgs(uint64_t target);
  // アドレスの推定解釈（停止中のみ）。現フレーム内なら $rbp±/$rsp+、シンボルなら <sym>+off、
  // PC と同じイメージ内なら current+off、別イメージなら <image>+off。どれにも当たらなければ空。
  // describeCallArgs（memcpy 等の引数）や syscall 表示（mach_msg バッファ等）のアドレス併記に共用。
  std::string describePtr(uint64_t addr);
  // 停止位置が call 命令なら、その飛び先（直値 / 間接は BranchResolver で解決）に describeCallArgs を
  // 適用した注釈を返す。call でない・解決不能・該当関数でなければ空文字。停止中のみ有効。
  std::string callAnnotationAtStop();

  // [start, start+size) を 64KB ずつ読んで 0 以外のバイトを探した結果。
  struct NonZeroResult {
    bool any = false;         // 0 以外が見つかったか
    uint64_t firstAddr = 0;   // 最初の非 0 バイトのアドレス
    uint8_t firstVal = 0;     // その値
    uint64_t count = 0;       // 非 0 バイトの総数
    uint64_t scanned = 0;     // 実際に読めたバイト数
    bool truncated = false;   // 読めない領域で途中打ち切りしたか
  };
  NonZeroResult scanNonZero(uint64_t start, uint64_t size);

  // 実行時アドレスのソース位置（dSYM / debug map の DWARF 行情報）。見つかれば true
  // （out.text にソース行も）。
  bool sourceLineFor(uint64_t addr, SourceLoc& out);

  // ---- DWARF 型情報（:struct / :types。-g ビルド／dSYM が要る） ----
  // 型名から型を引く。探す順: 既定ライブラリ → addrHint のイメージ → 全イメージ横断。
  // 見つかれば型を返し owner に DwarfTypes を入れる。無ければ nullptr。
  const DwType* findType(const std::string& name, const DwarfTypes*& owner, uint64_t addrHint = 0);
  // 型名の一覧（集約型/enum/typedef）。imgName 空なら主実行ファイル。filter で部分一致（小文字化）。
  std::vector<std::string> typeNames(const std::string& imgName, const std::string& filter);
  // :struct <型名>,<addr>: addr のメモリを DWARF 型として展開した表示行（日本語ラベル。先頭は見出し）。
  // 型が無ければ空（err に理由）。-g/dSYM 前提。停止中でなくても attach 中なら読める。
  std::vector<std::string> structDump(const std::string& typeName, uint64_t addr, std::string& err);

  // :what / describe 用の VM リージョン情報。指定アドレスを含むリージョンの範囲・保護・用途タグ。
  struct RegionInfo {
    bool ok = false;
    uint64_t base = 0, size = 0;
    int prot = 0;          // 現在保護（VM_PROT_READ|WRITE|EXECUTE）
    unsigned userTag = 0;  // VM_MEMORY_*（STACK / MALLOC 系 など）
    int shareMode = 0;     // SM_*
  };
  bool regionOf(uint64_t addr, RegionInfo& out); // addr を含むリージョン（穴/未attach は false）

  // :what <addr>: アドレスの正体推定（イメージ/セグメント/セクション・VM リージョン・vtable/文字列・
  // ポインタ先）を日本語ラベル付きの行で返す（先頭は "0x.. の正体:" 見出し）。
  std::vector<std::string> whatIs(uint64_t addr);
  // :str[/x] <addr>: addr にある libc++ std::string（24 バイト, SSO。既定/alternate 両対応）を復号して返す。
  // 先頭行は見出し（short/long・レイアウト・長さ・データポインタ）、以降が内容。
  // asBytes=false は引用文字列 1 行、true はバイト配列（hex＋ASCII）ダンプ。読めなければ空で err。
  std::vector<std::string> cxxString(uint64_t addr, bool asBytes, std::string& err);
  // :map: libc++ std::map/std::set の __tree を走査してノード/値をダンプした行を返す。title に見出し。
  std::vector<std::string> mapWalk(uint64_t treeAddr, const std::string& spec, uint64_t valoff,
                                   long wantNodes, long derefBytes, std::string& title);
  // libc++ std::vector の先頭 3 ポインタ begin/end/cap を読んで妥当性検証。成功で true。
  // :vec のダンプ経路（:x へ委譲）と型付き列挙（cxxVector）の両方が使う。
  bool vectorRange(uint64_t addr, uint64_t& begin, uint64_t& end, uint64_t& cap, std::string& err);
  // :vec: libc++ std::vector（先頭 3 ポインタ begin/end/cap）の内容。spec 空＝[begin,end) の hex＋ASCII
  // ダンプ（vector<uint8_t>/バイナリ）、spec あり＝単位(b/h/w/g)を要素サイズとして型付き列挙（件数は自動）。
  // count>0 で表示上限、derefBytes>0 かつ要素が 8B ポインタならその指す先も注記。読めなければ空で err。
  std::vector<std::string> cxxVector(uint64_t addr, const std::string& spec, long count,
                                     long derefBytes, std::string& err);

  // :fnsize: 関数サイズ推定の結果。start/end は実行時アドレス。size = end - start。
  struct FuncExtent {
    bool ok = false;
    uint64_t start = 0, end = 0, size = 0, rawEnd = 0;
    std::string name, image, method, note;
  };
  FuncExtent estimateFuncSize(uint64_t addr);
  // :fnsize の表示行（日本語ラベル。先頭が見出し）。推定不能なら空（err に理由）。停止中に呼ぶ。
  std::vector<std::string> funcSizeLines(uint64_t addr, std::string& err);

  // addr から len バイトを「読めない範囲があってもエラーにせず」読む。読めたバイトは readable[i]=1、
  // 読めないページは 0（buf はゼロ）。ページ境界ごとにプローブ。:struct / :map が使う。
  void readMemoryTolerant(uint64_t addr, uint8_t* buf, std::vector<char>& readable, size_t len);

  // ロード済み全イメージのシンボルをバックグラウンドで先読み・キャッシュする（一度だけ起動。冪等）。
  // 無効化は warmer().setEnabled(false)。
  void warmSymbols();

  // ---- EvalContext（Expression 用） ----
  bool evalStopped() override { return stepper_.stopped(); }
  bool evalReadRegister(const std::string& loweredName, uint64_t& out) override;
  bool evalReadMemory(uint64_t addr, void* buf, size_t len) override { return target_.readMemory(addr, buf, len); }
  ImageList& evalImages() override { return images_; }
  Symbols& evalSymbols() override { return symbols_; }
  const Image* evalDefaultLibImage() override { return defaultLibImage(); }
  const Image* evalDefaultLibExplicit() override {
    return defaultLib_.empty() ? nullptr : images_.byName(defaultLib_);
  }

private:
  // メイン実行ファイル（MH_EXECUTE）のエントリ点を実行時アドレスで返す（0=不明）。launch の初期停止用。
  uint64_t findEntryPoint();
  bool installExceptionHandler(Msg& err);
  DwarfLines* linesForImage(const Image& img);

  SessionSink& sink_;
  // メンバの並び = 生成順（後のものが前のものを参照する）。破棄は逆順だが、~TargetSession が
  // 先に detach() でスレッドを全部止めるので、破棄順に依存する処理は残らない。
  Target target_;
  Breakpoints bps_;
  ExceptionServer es_;
  ImageList images_;
  Symbols symbols_;
  Annotations annots_;   // ユーザ注釈（名前／メモ）。symbols_ に重ねる
  DyldNotifier dyld_;
  ThreadNotifier threadNotifier_; // 新スレッド追従フック（_pthread_start）。images_/symbols_ を使うので後に置く
  Stepper stepper_;
  SyscallMonitor scmon_;
  SymbolWarmer warmer_;
  ExitMonitor exitMon_;

  std::string defaultLib_; // uselib で設定する既定ライブラリ名（空＝主実行ファイル）
  // DWARF 行情報（イメージ UUID でキャッシュ、遅延ロード）。
  std::unordered_map<std::string, DwarfLines> lineCache_;
};

} // namespace ta2
