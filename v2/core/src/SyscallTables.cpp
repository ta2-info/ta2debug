#include "core/SyscallTables.h"

// v1 src/core/Session.cpp の無名名前空間（kScalls / kScallNames / kMachTraps / dec* / joinFlags）を
// そのまま移したもの。表の中身・デコード規則は変えていない（設計書 §4.2）。
// 表は言語非依存データ（syscall 名・フラグ名は翻訳対象外。§8.1-4）。

#include <cctype>
#include <cstdio>
#include <cstring>

#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <mach/mach.h>
#include <mach/message.h>
#include <mach/port.h>
#include <mach/vm_prot.h>
#include <mach/vm_statistics.h>

namespace ta2 {
namespace syscall_tables {

namespace {
// システムコール表。sig は引数ごとの型: d=10進, x=16進, p=ポインタ, s=C文字列(参照先), B=バッファ(長さは次の引数)。
const Entry kScalls[] = {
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
const Entry kMachTraps[] = {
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
} // namespace

const Entry* findBsd(uint64_t num) {
  for (const auto& s : kScalls) if ((uint64_t)s.num == num) return &s;
  return nullptr;
}

const char* bsdName(uint64_t num) {
  for (const auto& s : kScallNames) if ((uint64_t)s.num == num) return s.name;
  return nullptr;
}

const Entry* findMachTrap(uint64_t num) {
  for (const auto& m : kMachTraps) if ((uint64_t)m.num == num) return &m;
  return nullptr;
}

namespace {
struct FlagBit { uint64_t bit; const char* name; };
static std::string joinFlags(uint64_t v, const FlagBit* bits, size_t n) {
  std::string out;
  for (size_t i = 0; i < n; i++) if (v & bits[i].bit) { if (!out.empty()) out += "|"; out += bits[i].name; }
  char hx[20]; snprintf(hx, sizeof(hx), "0x%llx", (unsigned long long)v);
  if (out.empty()) return hx;
  return out + " (" + hx + ")";
}

} // namespace

std::string decOpenFlags(uint64_t v) {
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
std::string decProt(uint64_t v) {
  if (v == 0) return "PROT_NONE (0x0)";
  static const FlagBit B[] = {{PROT_READ,"PROT_READ"},{PROT_WRITE,"PROT_WRITE"},{PROT_EXEC,"PROT_EXEC"}};
  return joinFlags(v, B, 3);
}
std::string decMapFlags(uint64_t v) {
  static const FlagBit B[] = {
    {MAP_SHARED,"MAP_SHARED"},{MAP_PRIVATE,"MAP_PRIVATE"},{MAP_FIXED,"MAP_FIXED"},{MAP_ANON,"MAP_ANON"},
  };
  return joinFlags(v, B, 4);
}
std::string decAccess(uint64_t v) {
  if (v == F_OK) return "F_OK (0x0)";
  static const FlagBit B[] = {{R_OK,"R_OK"},{W_OK,"W_OK"},{X_OK,"X_OK"}};
  return joinFlags(v, B, 3);
}
std::string decWhence(uint64_t v) {
  const char* s = v == SEEK_SET ? "SEEK_SET" : v == SEEK_CUR ? "SEEK_CUR" : v == SEEK_END ? "SEEK_END" : nullptr;
  if (s) return s;
  char hx[20]; snprintf(hx, sizeof(hx), "0x%llx", (unsigned long long)v); return hx;
}
std::string decSignal(uint64_t v) {
  const char* s = (v > 0 && v < (uint64_t)NSIG) ? sys_signame[v] : nullptr;
  char buf[24];
  if (s) { snprintf(buf, sizeof(buf), "SIG%s", s); for (char* p = buf + 3; *p; p++) *p = (char)toupper((unsigned char)*p); return buf; }
  snprintf(buf, sizeof(buf), "%lld", (long long)v); return buf;
}
std::string decMachOption(uint64_t v) {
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
std::string decPortName(uint64_t v) {
  uint32_t n = (uint32_t)v;
  if (n == 0) return "MACH_PORT_NULL";
  if (n == (uint32_t)~0u) return "MACH_PORT_DEAD";
  char b[16]; snprintf(b, sizeof(b), "0x%x", n); return b;
}
std::string decPortRight(uint64_t v) {
  switch (v) {
    case MACH_PORT_RIGHT_SEND: return "MACH_PORT_RIGHT_SEND";
    case MACH_PORT_RIGHT_RECEIVE: return "MACH_PORT_RIGHT_RECEIVE";
    case MACH_PORT_RIGHT_SEND_ONCE: return "MACH_PORT_RIGHT_SEND_ONCE";
    case MACH_PORT_RIGHT_PORT_SET: return "MACH_PORT_RIGHT_PORT_SET";
    case MACH_PORT_RIGHT_DEAD_NAME: return "MACH_PORT_RIGHT_DEAD_NAME";
    default: { char b[24]; snprintf(b, sizeof(b), "right(%lld)", (long long)v); return b; }
  }
}
std::string decMsgType(uint64_t v) { // disposition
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
std::string decVmFlags(uint64_t v) {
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
std::string decMsghBits(uint32_t bits) {
  std::string s = "remote=" + decMsgType(MACH_MSGH_BITS_REMOTE(bits));
  uint32_t loc = MACH_MSGH_BITS_LOCAL(bits);
  if (loc) s += " local=" + decMsgType(loc);
  if (bits & MACH_MSGH_BITS_COMPLEX) s += " COMPLEX";
  return s;
}
const char* machDescType(uint32_t t) {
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
// userspace(libsyscall) ビルドの並びを XNU osfmk/mach/*.defs から採録。返信は id+100。
namespace {
struct MigSubsystem { uint32_t base; const char* name; const char* const* routines; size_t count; };

const char* const kMig_mach_host[] = { // base 200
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
const char* const kMig_host_priv[] = { // base 400
  "host_get_boot_info","host_reboot","host_priv_statistics","host_default_memory_manager",
  "vm_wire","thread_wire","vm_allocate_cpm","host_processors","host_get_clock_control",
  "kmod_create","kmod_destroy","kmod_control","host_get_special_port","host_set_special_port",
  "host_set_exception_ports","host_get_exception_ports","host_swap_exception_ports",
  nullptr,"mach_vm_wire","host_processor_sets","host_processor_set_priv",nullptr,nullptr,
  "host_set_UNDServer","host_get_UNDServer","kext_request",
};
const char* const kMig_exc[] = { // base 2401
  "exception_raise","exception_raise_state","exception_raise_state_identity",
};
const char* const kMig_mach_exc[] = { // base 2405
  "mach_exception_raise","mach_exception_raise_state","mach_exception_raise_state_identity",
};
const char* const kMig_mach_port[] = { // base 3200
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
const char* const kMig_task[] = { // base 3400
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
const char* const kMig_thread_act[] = { // base 3600
  "thread_terminate","act_get_state","act_set_state","thread_get_state","thread_set_state",
  "thread_suspend","thread_resume","thread_abort","thread_abort_safely","thread_depress_abort",
  "thread_get_special_port","thread_set_special_port","thread_info","thread_set_exception_ports",
  "thread_get_exception_ports","thread_swap_exception_ports","thread_policy","thread_policy_set",
  "thread_policy_get","thread_sample","etap_trace_thread","thread_assign","thread_assign_default",
  "thread_get_assignment","thread_set_policy","thread_get_mach_voucher","thread_set_mach_voucher",
  "thread_swap_mach_voucher","thread_convert_thread_state",
};
const char* const kMig_vm_map[] = { // base 3800
  "vm_region","vm_allocate","vm_deallocate","vm_protect","vm_inherit","vm_read","vm_read_list",
  "vm_write","vm_copy","vm_read_overwrite","vm_msync","vm_behavior_set","vm_map",
  "vm_machine_attribute","vm_remap","task_wire","mach_make_memory_entry","vm_map_page_query",
  "mach_vm_region_info","vm_mapped_pages_info",nullptr,"vm_region_recurse","vm_region_recurse_64",
  "mach_vm_region_info_64","vm_region_64","mach_make_memory_entry_64","vm_map_64",
};
const char* const kMig_mach_vm[] = { // base 4800
  "mach_vm_allocate","mach_vm_deallocate","mach_vm_protect","mach_vm_inherit","mach_vm_read",
  "mach_vm_read_list","mach_vm_write","mach_vm_copy","mach_vm_read_overwrite","mach_vm_msync",
  "mach_vm_behavior_set","mach_vm_map","mach_vm_machine_attribute","mach_vm_remap",
  "mach_vm_page_query","mach_vm_region_recurse","mach_vm_region","mach_make_memory_entry",
  "mach_vm_purgable_control","mach_vm_page_info","mach_vm_page_range_query","mach_vm_remap_new",
};

const MigSubsystem kMigSubsystems[] = {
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
} // namespace

std::string migMsgName(uint32_t id) {
  uint32_t req = id;
  bool reply = false;
  for (const auto& s : kMigSubsystems) {        // 応答は要求 id+100
    if (id >= s.base + 100 && id < s.base + 100 + s.count) { req = id - 100; reply = true; break; }
  }
  for (const auto& s : kMigSubsystems) {
    if (req >= s.base && req < s.base + s.count) {
      const char* nm = s.routines[req - s.base];
      std::string out = nm ? std::string(nm) : (std::string(s.name) + "+" + std::to_string(req - s.base));
      if (reply) out += " (reply)";
      return out;
    }
  }
  return "";
}

} // namespace syscall_tables
} // namespace ta2
