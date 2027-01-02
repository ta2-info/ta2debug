#pragma once

// L2 Facade/API（ta2engine）: エンジンへの全操作（設計書 §6.2）。Debugger::post() へ渡す。
// 構造体の std::variant。アドレスを取るものは数値でも式でも渡せる（AddrSpec）。
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include <sys/types.h>

#include "engine/Types.h"

namespace ta2 {
namespace engine {
namespace cmd {

struct Attach   { pid_t pid = 0; };
struct Launch   { std::vector<std::string> args; bool keepRoot = false; };  // args[0]=実行ファイルパス。keepRoot=runroot（降格しない）
struct Restart  {};                                  // 同じ引数で起動し直し、ブレイクを引き継ぐ
struct Detach   {};
struct Continue {};
struct StepInto {};
struct StepOver { bool hw = false; };                // hw=true: nh（戻り先を HW ブレイクで張る）
struct Auto     { unsigned mask = 7; };              // 1=call 2=syscall 4=ret

struct AddBreakpoint      { AddrSpec at; BpKind kind = BpKind::Soft; WatchParams watch; bool oneshot = false; }; // oneshot=true: tb/tbh（一度きり）
struct RemoveBreakpoint   { BpRef ref; std::optional<int> reservedPid; }; // reservedPid あり=名前予約(P{pid})の取消
struct ToggleEnabled      { BpRef ref; };
struct ToggleBreakpointAt { uint64_t addr = 0; };    // b キー / クリック。あれば解除、無ければソフトで設定
// 種別変換・移動・ウォッチ条件変更。失敗時は元の種別・アドレスへ巻き戻す（id は変わる）。
struct RebuildBreakpoint  { int id = 0; BpKind kind = BpKind::Soft; uint64_t addr = 0; WatchParams watch; };
struct SaveBreakpoints    {};

struct SetRegister  { std::string name; AddrSpec value; };
struct WriteMemory  { AddrSpec at; std::vector<uint8_t> bytes; };            // setmem <式>,<HEX列>
struct WriteValue   { AddrSpec at; AddrSpec value; int size = 8; };          // setmem1/2/4/8（リトルエンディアン）
struct FillMemory   { AddrSpec at; AddrSpec value; AddrSpec size; };         // memset
struct DumpToFile   { AddrSpec at; AddrSpec size; std::string path; };       // wf
struct LoadFromFile { AddrSpec at; AddrSpec size; std::string path; };       // rf

// name あり: 名前を付ける（memo が非空ならメモも）。name なし: メモだけ設定（空メモで削除）。
struct SetAnnotation    { AddrSpec at; std::optional<std::string> name; std::optional<std::string> memo; };
struct RemoveAnnotation { AddrSpec at; };
// m キー: 未登録なら func<0 詰め 16 進オフセット> で登録、登録済みなら既存内容を返す（AnnotationEdit）。
struct AutoAnnotate     { uint64_t addr = 0; };
struct SetDefaultLib    { std::string name; };       // 空で解除

struct SyscallWatch    { std::string filter; };      // ""/"all" で全件集計、名前でトレース
struct SyscallWatchOff {};
struct SyscallStop     { std::string filter; };
struct SyscallStopOff  {};

struct Evaluate { std::string expr; };               // :p / :dis の移動先。結果は CommandResult::value
struct Describe { AddrSpec at; };                    // :sym。value + where
// :x。spec が空なら従来の 16 進ダンプ（classicBytes バイト）、あれば x/NFS。結果は payload の ExamineResult。
struct Examine  { AddrSpec at; std::string spec; int classicBytes = 64; };
struct SetDisasmSyntax { bool intel = false; };
struct RestoreText { std::string image; };           // restoretext [イメージ名]（空=主実行ファイル）。__TEXT をディスクから復元
// call <関数式>(<引数式>, …): 対象内で関数を呼び、戻り値（rax/x0）を value に返す。
// 第1弾は整数/ポインタ引数（x86:6/arm64:8 本まで）と整数/ポインタ戻り値のみ。停止中のみ。
struct Call { AddrSpec callee; std::vector<AddrSpec> args; };
// nz: 範囲に 0 以外のバイトがあるか探す。second は sizeMode ならサイズ、そうでなければ終了アドレス。
struct ScanNonZero { AddrSpec at; AddrSpec second; bool sizeMode = false; };
// :struct <型名>,<式>。式を評価したアドレスのメモリを DWARF 型として展開（結果は LinesResult）。
struct StructDump { std::string typeName; AddrSpec at; };
// :types [ライブラリ] [絞込]。型名一覧（結果は LinesResult）。
struct TypeList { std::string image; std::string filter; };
// :what <式>。アドレスの正体推定（結果は LinesResult）。
struct WhatIs { AddrSpec at; };
// :str[/x] <式>。式のアドレスにある libc++ std::string（SSO）を復号して内容表示（結果は LinesResult）。
// hex=true（str/x）は文字列でなくバイト配列（hex＋ASCII ダンプ）で表示（バイナリ std::string 用）。
struct StrDump { AddrSpec at; bool hex = false; };
// :map[/[キー書式:]値書式] <tree式> [値オフセット|auto] [件数] [ポインタ先バイト数]。libc++ std::map/std::set の __tree 走査（結果は LinesResult）。
// 書式は "キー書式:値書式"。キー書式省略＝文字列キー（ASCII 推定）。値書式の先頭 @v=std::vector / @s=std::string で
//   値が STL のとき 1 段だけインライン展開（@v の残りは要素書式）。valoff=~0ULL は「省略/auto」＝pair<const K,V> の
//   レイアウト（0x20 + round_up(sizeof(K), alignof(V))）から自動算出。
struct MapWalk { AddrSpec at; std::string spec; uint64_t valoff = ~0ULL; long nodes = -1; long derefBytes = 0; };
// :vec[/書式] <式> [件数] [ポインタ先バイト数]。libc++ std::vector（先頭3ポインタ begin/end/cap）の内容表示。
// dump=true（無書式 / 単位なし書式＝例 /x）: [begin,end) を :x と同じクラシックダンプ（ExamineResult / ShowExamine）。
//   count は表示バイト数（省略時は size ぶん）。vector<uint8_t> 等バイナリ向け。
// dump=false（単位付き書式＝/wd /fg /xg 等）: 単位(b/h/w/g)を要素サイズとして型付き列挙（LinesResult）。
//   count は表示要素数、derefBytes>0 かつ要素が 8B ポインタならその指す先も注記。
struct VecDump { AddrSpec at; std::string spec; long count = -1; long derefBytes = 0; bool dump = false; };
// :fnsize [式]。関数サイズ推定（結果は LinesResult）。式省略時は停止 PC（$pc）。
struct FuncSize { AddrSpec at; };

} // namespace cmd

using Command = std::variant<
  cmd::Attach, cmd::Launch, cmd::Restart, cmd::Detach,
  cmd::Continue, cmd::StepInto, cmd::StepOver, cmd::Auto,
  cmd::AddBreakpoint, cmd::RemoveBreakpoint, cmd::ToggleEnabled, cmd::ToggleBreakpointAt,
  cmd::RebuildBreakpoint, cmd::SaveBreakpoints,
  cmd::SetRegister, cmd::WriteMemory, cmd::WriteValue, cmd::FillMemory, cmd::DumpToFile, cmd::LoadFromFile,
  cmd::SetAnnotation, cmd::RemoveAnnotation, cmd::AutoAnnotate, cmd::SetDefaultLib,
  cmd::SyscallWatch, cmd::SyscallWatchOff, cmd::SyscallStop, cmd::SyscallStopOff,
  cmd::Evaluate, cmd::Describe, cmd::Examine, cmd::SetDisasmSyntax, cmd::ScanNonZero,
  cmd::RestoreText, cmd::Call,
  cmd::StructDump, cmd::TypeList, cmd::WhatIs, cmd::StrDump, cmd::MapWalk, cmd::VecDump, cmd::FuncSize>;

} // namespace engine
} // namespace ta2
