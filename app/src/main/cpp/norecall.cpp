#include <jni.h>
#include <android/log.h>
#include <dlfcn.h>
#include <elf.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#define LOG_TAG "NoRecall"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

static constexpr const char* LIB_TARGET = "libjmtoolkit.so";

// 接收撤回链路（void 返回）：全部重定向到 noop
static constexpr const char* SYM_VOID[] = {
    "_ZN2JM6MsgMgr14onReceiveEventERKNS_14RecallMsgEventE",
    "_ZN2JM10SubscriberINS_14RecallMsgEventEE7publishERKS1_",
    "_ZN2JM10SubscriberINS_14RecallMsgEventEE4stubINS_6MsgMgrEEEvPvRKS1_",
    "_ZN2JM10SubscriberINS_14RecallMsgEventEE3addINS_6MsgMgrEEEvPT_",
    "_ZN2JM8EventBus9subscribeINS_14RecallMsgEventENS_6MsgMgrEEEvPT0_",
};
static constexpr int SYM_VOID_COUNT = sizeof(SYM_VOID) / sizeof(SYM_VOID[0]);

// 接收撤回链路（bool 返回）：重定向到返回 false，从 JSON 解析阶段掐断
static constexpr const char* SYM_BOOL[] = {
    "_ZN2JM4JSON17parseWithoutResetINS_21RecallMsgEventWrapperEEEbRT_PKc",
    "_ZN2JM4JSON17parseWithoutResetINS_14RecallMsgEventEEEbRT_PKc",
};
static constexpr int SYM_BOOL_COUNT = sizeof(SYM_BOOL) / sizeof(SYM_BOOL[0]);

// 可选：本机主动撤回（默认不启用）
static constexpr const char* SYM_OUTGOING[] = {
    "_ZN2JM6MsgMgr9recallMsgERKNSt6__ndk112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEENS_8CallbackE",
    "_ZN2JM8MsgAgent9recallMsgERKNS_15RecallMsgParamsENS_8CallbackE",
};
static constexpr int SYM_OUTGOING_COUNT = sizeof(SYM_OUTGOING) / sizeof(SYM_OUTGOING[0]);

// native -> Dart 的两个出口：撤回本质是服务端把消息 status 同步为 5，
// 在这两个出口把消息对象的 "status":5 中和为 "status":0，UI 就不会显示「已撤回」
static constexpr const char* SYM_UNIFIED_CB[] = {
    "_Z17onUnifiedCallbackPKcS0_Pv",
};
static constexpr const char* SYM_EVENT_CB[] = {
    "_Z15onEventCallbackPKcPv",
};

__attribute__((noinline, used)) static void norecall_void_noop() {}
__attribute__((noinline, used)) static int norecall_ret_zero() { return 0; }

// 实测签名：onUnifiedCallback(const char* result, const char* content, void* extra)
// 第一个参数是 {"code":0,...} 状态串，第二个参数才是消息 JSON
typedef void (*UnifiedCallbackFn)(const char*, const char*, void*);
typedef void (*EventCallbackFn)(const char*, void*);

static UnifiedCallbackFn g_orig_unified = nullptr;
static EventCallbackFn g_orig_event = nullptr;
static int g_neutralized = 0;
static int g_unified_calls = 0;
static int g_event_calls = 0;

// （这是被撤回）的 UTF-8 字节，避免源文件编码差异
static constexpr const char* RECALL_MARK =
    "\xef\xbc\x88\xe8\xbf\x99\xe6\x98\xaf\xe8\xa2\xab\xe6\x92\xa4\xe5\x9b\x9e\xef\xbc\x89";
static constexpr size_t RECALL_MARK_LEN = 21;
static constexpr size_t NONE = static_cast<size_t>(-1);

static size_t skip_json_ws(const char* s, size_t i, size_t end) {
    while (i < end && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
    return i;
}

/** 在结构层跳过一个 JSON 字符串字面量，返回结束引号的下标 */
static size_t find_string_end(const char* s, size_t start, size_t end) {
    size_t i = start;
    while (i < end) {
        if (s[i] == '\\') { i += 2; continue; }
        if (s[i] == '"') return i;
        ++i;
    }
    return NONE;
}

static bool contains_bytes(const char* s, size_t start, size_t end,
                           const char* needle, size_t nlen) {
    if (end - start < nlen) return false;
    for (size_t i = start; i + nlen <= end; ++i) {
        if (s[i] == needle[0] && std::memcmp(s + i, needle, nlen) == 0) return true;
    }
    return false;
}

/**
 * 在 msg.content 的字符串内容里定位内层 \"content\":\"<TEXT>\" 的结束引号位置，
 * 也就是应该插入「（这是被撤回）」的偏移。
 * msg.content 形如：{\"content\":\"原文\",\"contentZhTw\":\"\",...}
 */
static size_t find_inner_content_insert(const char* s, size_t start, size_t end) {
    static constexpr char PAT[] = "\\\"content\\\":\\\"";
    constexpr size_t PAT_LEN = sizeof(PAT) - 1; // 14
    if (contains_bytes(s, start, end, RECALL_MARK, RECALL_MARK_LEN)) return NONE;

    for (size_t p = start; p + PAT_LEN <= end; ++p) {
        if (std::memcmp(s + p, PAT, PAT_LEN) != 0) continue;
        size_t j = p + PAT_LEN;
        while (j < end) {
            if (s[j] == '\\') {
                if (j + 1 < end && s[j + 1] == '"') {
                    size_t k = skip_json_ws(s, j + 2, end);
                    if (k >= end || s[k] == ',' || s[k] == '}') return j;
                    j += 2;
                    continue;
                }
                j += (j + 1 < end) ? 2 : 1;
                continue;
            }
            ++j;
        }
    }
    return NONE;
}

/**
 * 对 onEventCallback / onUnifiedCallback 的 JSON：
 * 1) 把消息对象的 "status":5 改成 "status":0；
 * 2) 在同一消息对象的 content 内层 JSON 的 "content" 文本末尾追加「（这是被撤回）」。
 * 只做结构层扫描 + 原地定点编辑，不重建 JSON、不引入 C++ STL，且幂等。
 */
static char* neutralize_recalled_status(const char* content, int* out_marks) {
    if (out_marks) *out_marks = 0;
    if (!content) return nullptr;
    if (!std::strstr(content, "\"status\"")) return nullptr;
    if (!std::strstr(content, "\"msgId\"") &&
        !std::strstr(content, "\"msgs\"") &&
        !std::strstr(content, "msgId:")) return nullptr;

    size_t len = std::strlen(content);
    constexpr int MAX_EDITS = 128;
    struct Edit { size_t pos; bool insert; };
    Edit edits[MAX_EDITS];
    int n_edits = 0;

    struct Obj { size_t status_pos; size_t content_s; size_t content_e; };
    Obj stack[32];
    int depth = 0;

    size_t i = 0;
    while (i < len) {
        char c = content[i];
        if (c == '{') {
            if (depth < 32) stack[depth++] = {NONE, NONE, NONE};
            ++i;
            continue;
        }
        if (c == '}') {
            if (depth > 0 && n_edits < MAX_EDITS) {
                Obj o = stack[--depth];
                if (o.status_pos != NONE && o.content_s != NONE) {
                    size_t ins = find_inner_content_insert(content, o.content_s, o.content_e);
                    if (ins != NONE) edits[n_edits++] = {ins, true};
                }
            } else if (depth > 0) {
                --depth;
            }
            ++i;
            continue;
        }
        if (c == '"') {
            size_t s = i + 1;
            size_t e = find_string_end(content, s, len);
            if (e == NONE) break;
            size_t k = skip_json_ws(content, e + 1, len);
            if (k < len && content[k] == ':') {
                size_t v = skip_json_ws(content, k + 1, len);
                bool is_status = (e - s == 6 && std::memcmp(content + s, "status", 6) == 0);
                bool is_content = (e - s == 7 && std::memcmp(content + s, "content", 7) == 0);
                if (is_status && v < len && content[v] == '5' && n_edits < MAX_EDITS) {
                    size_t r = skip_json_ws(content, v + 1, len);
                    if (r < len && (content[r] == ',' || content[r] == '}' || content[r] == ']')) {
                        edits[n_edits++] = {v, false};
                        if (depth > 0 && stack[depth - 1].status_pos == NONE)
                            stack[depth - 1].status_pos = v;
                    }
                } else if (is_content && v < len && content[v] == '"') {
                    size_t ve = find_string_end(content, v + 1, len);
                    if (ve != NONE && depth > 0 && stack[depth - 1].content_s == NONE) {
                        stack[depth - 1].content_s = v + 1;
                        stack[depth - 1].content_e = ve;
                    }
                    if (ve != NONE) { i = ve + 1; continue; }
                }
            }
            i = e + 1;
            continue;
        }
        ++i;
    }
    if (n_edits == 0) return nullptr;

    int n_marks = 0;
    for (int j = 0; j < n_edits; ++j) if (edits[j].insert) ++n_marks;

    size_t cap = len + static_cast<size_t>(n_marks) * RECALL_MARK_LEN + 1;
    char* buf = static_cast<char*>(std::malloc(cap));
    if (!buf) return nullptr;
    std::memcpy(buf, content, len + 1);

    // 从后往前应用编辑，前面的偏移不受影响
    for (int j = n_edits - 1; j > 0; --j) {
        for (int k = 0; k < j; ++k) {
            if (edits[k].pos < edits[j].pos) {
                Edit tmp = edits[k]; edits[k] = edits[j]; edits[j] = tmp;
            }
        }
    }
    for (int j = 0; j < n_edits; ++j) {
        size_t p = edits[j].pos;
        if (p >= len) continue;
        if (edits[j].insert) {
            std::memmove(buf + p + RECALL_MARK_LEN, buf + p, len - p + 1);
            std::memcpy(buf + p, RECALL_MARK, RECALL_MARK_LEN);
            len += RECALL_MARK_LEN;
        } else {
            buf[p] = '0';
        }
    }
    if (out_marks) *out_marks = n_marks;
    return buf;
}

__attribute__((noinline, used))
static void norecall_unified_cb(const char* result, const char* content, void* extra) {
    if (!g_orig_unified) return;
    int calls = __atomic_add_fetch(&g_unified_calls, 1, __ATOMIC_RELAXED);
    if (calls <= 2)
        LOGI("UNIFIED CB ENTER #%d content_len=%zu", calls, content ? std::strlen(content) : 0);
    int marks = 0;
    char* buf = neutralize_recalled_status(content, &marks);
    int cnt = 0;
    if (buf) {
        cnt = __atomic_add_fetch(&g_neutralized, 1, __ATOMIC_RELAXED);
        if (cnt <= 5 || cnt % 20 == 0)
            LOGI("NEUTRALIZED+MARKED marks=%d in onUnifiedCallback (count=%d)", marks, cnt);
    }
    g_orig_unified(result, buf ? buf : content, extra);
    if (buf) std::free(buf);
}

__attribute__((noinline, used))
static void norecall_event_cb(const char* content, void* extra) {
    if (!g_orig_event) return;
    int calls = __atomic_add_fetch(&g_event_calls, 1, __ATOMIC_RELAXED);
    if (calls <= 2)
        LOGI("EVENT CB ENTER #%d len=%zu", calls, content ? std::strlen(content) : 0);
    int marks = 0;
    char* buf = neutralize_recalled_status(content, &marks);
    int cnt = 0;
    if (buf) {
        cnt = __atomic_add_fetch(&g_neutralized, 1, __ATOMIC_RELAXED);
        if (cnt <= 5 || cnt % 20 == 0)
            LOGI("NEUTRALIZED+MARKED marks=%d in onEventCallback (count=%d)", marks, cnt);
    }
    g_orig_event(buf ? buf : content, extra);
    if (buf) std::free(buf);
}

static bool g_patched = false;
static bool g_outgoing_patched = false;
static bool g_inline_hooked = false;
static bool g_checked_switch = false;
static bool g_disabled = false;
static bool g_diag_only = false;

static void check_switches() {
    if (g_checked_switch) return;
    g_checked_switch = true;
    if (access("/data/local/tmp/norecall_off", F_OK) == 0) g_disabled = true;
    if (access("/data/local/tmp/norecall_diag", F_OK) == 0) g_diag_only = true;
    if (g_disabled) LOGI("disabled by /data/local/tmp/norecall_off");
    if (g_diag_only) LOGI("diag mode: /data/local/tmp/norecall_diag");
}

static int find_mapping(uintptr_t addr, uintptr_t* base, size_t* length, char* perms_out) {
    FILE* fp = fopen("/proc/self/maps", "r");
    if (!fp) return 0;
    char line[1024];
    int ok = 0;
    while (fgets(line, sizeof(line), fp)) {
        unsigned long long s = 0, e = 0;
        char perms[8] = {0};
        if (sscanf(line, "%llx-%llx %7s", &s, &e, perms) != 3) continue;
        if (addr >= (uintptr_t)s && addr < (uintptr_t)e) {
            *base = (uintptr_t)s;
            *length = (size_t)(e - s);
            if (perms_out) std::memcpy(perms_out, perms, 8);
            ok = 1;
            break;
        }
    }
    fclose(fp);
    return ok;
}

/** 通过 /proc/self/maps 找 libjmtoolkit.so 的 ELF 基址 */
static uintptr_t find_module_base() {
    FILE* fp = fopen("/proc/self/maps", "r");
    if (!fp) return 0;
    char line[1024];
    uintptr_t lowest = 0;
    while (fgets(line, sizeof(line), fp)) {
        if (!strstr(line, LIB_TARGET)) continue;
        unsigned long long s = 0, e = 0;
        char perms[8] = {0};
        if (sscanf(line, "%llx-%llx %7s", &s, &e, perms) != 3) continue;
        if (perms[0] != 'r') continue;
        if (std::memcmp(reinterpret_cast<const void*>((uintptr_t)s), ELFMAG, SELFMAG) != 0) continue;
        LOGI("ELF mapping %s base=0x%llx", perms, s);
        if (!lowest || (uintptr_t)s < lowest) lowest = (uintptr_t)s;
    }
    fclose(fp);
    return lowest;
}

/** 解析 PT_DYNAMIC 的 RELA / JMPREL，收集目标符号对应的 GOT 表项 */
static int collect_got_slots(uintptr_t base, bool outgoing,
                             uintptr_t* got_addrs, const char** got_names, int* got_kind, int max) {
    const Elf64_Ehdr* eh = reinterpret_cast<const Elf64_Ehdr*>(base);
    if (eh->e_ident[EI_CLASS] != ELFCLASS64 || eh->e_machine != EM_AARCH64) return -1;
    const Elf64_Phdr* ph = reinterpret_cast<const Elf64_Phdr*>(base + eh->e_phoff);
    uintptr_t dyn = 0;
    for (int i = 0; i < eh->e_phnum; ++i) {
        if (ph[i].p_type == PT_DYNAMIC) {
            dyn = base + ph[i].p_vaddr;
            break;
        }
    }
    if (!dyn) return -2;

    uintptr_t symtab = 0, strtab = 0, strsz = 0;
    uintptr_t rela = 0, relasz = 0, relaent = sizeof(Elf64_Rela);
    uintptr_t jmprel = 0, pltrelsz = 0;
    for (const Elf64_Dyn* d = reinterpret_cast<const Elf64_Dyn*>(dyn); d->d_tag != DT_NULL; ++d) {
        switch (d->d_tag) {
            case DT_SYMTAB:   symtab = base + d->d_un.d_ptr; break;
            case DT_STRTAB:   strtab = base + d->d_un.d_ptr; break;
            case DT_STRSZ:    strsz = d->d_un.d_val; break;
            case DT_RELA:     rela = base + d->d_un.d_ptr; break;
            case DT_RELASZ:   relasz = d->d_un.d_val; break;
            case DT_RELAENT:  relaent = d->d_un.d_val; break;
            case DT_JMPREL:   jmprel = base + d->d_un.d_ptr; break;
            case DT_PLTRELSZ: pltrelsz = d->d_un.d_val; break;
            default: break;
        }
    }
    if (!symtab || !strtab || !strsz) return -3;
    LOGI("dyn: symtab=0x%zx strtab=0x%zx rela=0x%zx(%zu) jmprel=0x%zx(%zu)",
         symtab - base, strtab - base, rela ? rela - base : 0, relasz,
         jmprel ? jmprel - base : 0, pltrelsz);

    int found = 0;
    auto match = [&](const char* name) -> int {
        if (outgoing) {
            for (int i = 0; i < SYM_OUTGOING_COUNT; ++i)
                if (std::strcmp(name, SYM_OUTGOING[i]) == 0) return 1;
            return 0;
        }
        for (int i = 0; i < SYM_VOID_COUNT; ++i)
            if (std::strcmp(name, SYM_VOID[i]) == 0) return 1;
        for (int i = 0; i < SYM_BOOL_COUNT; ++i)
            if (std::strcmp(name, SYM_BOOL[i]) == 0) return 2;
        return 0;
    };
    auto scan = [&](uintptr_t tab, uintptr_t size) {
        if (!tab || !size || !relaent) return;
        for (uintptr_t off = 0; off + sizeof(Elf64_Rela) <= size; off += relaent) {
            const Elf64_Rela* r = reinterpret_cast<const Elf64_Rela*>(tab + off);
            uint32_t si = static_cast<uint32_t>(r->r_info >> 32);
            const Elf64_Sym* s = reinterpret_cast<const Elf64_Sym*>(symtab + si * sizeof(Elf64_Sym));
            if (s->st_name >= strsz) continue;
            const char* name = reinterpret_cast<const char*>(strtab + s->st_name);
            if (!name[0]) continue;
            int kind = match(name);
            if (!kind) continue;
            uintptr_t slot = base + r->r_offset;
            int dup = 0;
            for (int i = 0; i < found; ++i) if (got_addrs[i] == slot) dup = 1;
            if (dup || found >= max) continue;
            got_addrs[found] = slot;
            got_names[found] = name;
            got_kind[found] = kind;
            ++found;
        }
    };
    scan(rela, relasz);
    scan(jmprel, pltrelsz);
    return found;
}

/**
 * 安装 16 字节 AArch64 inline hook：
 *   LDR X16, #8 ; BR X16 ; <64-bit addr>
 * 目标函数入口前 16 字节须为非 PC 相对指令（已静态验证）。
 * 原前 16 字节复制到 RWX trampoline，末尾跳回 target+16。
 */
static void* install_inline_hook(void* target, void* replacement) {
    uintptr_t page = 0;
    size_t length = 0;
    char perms[8] = {0};
    if (!find_mapping(reinterpret_cast<uintptr_t>(target), &page, &length, perms)) return nullptr;

    void* tramp = mmap(nullptr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (tramp == MAP_FAILED) {
        LOGE("mmap RWX trampoline failed errno=%d", errno);
        return nullptr;
    }
    uint32_t* t = reinterpret_cast<uint32_t*>(tramp);
    std::memcpy(t, target, 16); // 保存原 4 条指令
    uint64_t back = reinterpret_cast<uint64_t>(reinterpret_cast<uintptr_t>(target) + 16);
    t[4] = 0x58000050u; // LDR X16, #8
    t[5] = 0xd61f0200u; // BR X16
    t[6] = static_cast<uint32_t>(back & 0xffffffffu);
    t[7] = static_cast<uint32_t>(back >> 32);
    __builtin___clear_cache(reinterpret_cast<char*>(t), reinterpret_cast<char*>(t) + 32);

    int orig_prot = PROT_READ | (perms[1] == 'w' ? PROT_WRITE : 0)
                              | (perms[2] == 'x' ? PROT_EXEC : 0);
    if (mprotect(reinterpret_cast<void*>(page), length, orig_prot | PROT_WRITE) != 0) {
        LOGE("mprotect target RW failed errno=%d", errno);
        munmap(tramp, 4096);
        return nullptr;
    }
    uint64_t repl = reinterpret_cast<uint64_t>(reinterpret_cast<uintptr_t>(replacement));
    volatile uint32_t* dst = reinterpret_cast<volatile uint32_t*>(target);
    dst[0] = 0x58000050u;
    dst[1] = 0xd61f0200u;
    dst[2] = static_cast<uint32_t>(repl & 0xffffffffu);
    dst[3] = static_cast<uint32_t>(repl >> 32);
    __builtin___clear_cache(static_cast<char*>(target), static_cast<char*>(target) + 16);
    if ((orig_prot & PROT_WRITE) == 0) {
        if (mprotect(reinterpret_cast<void*>(page), length, orig_prot) != 0)
            LOGW("restore target prot failed errno=%d", errno);
    }
    return tramp;
}

/** 从运行时 ELF 动态符号表按名字取绝对地址 */
static void* find_symbol_addr(uintptr_t base, const char* target) {
    const Elf64_Ehdr* eh = reinterpret_cast<const Elf64_Ehdr*>(base);
    if (eh->e_ident[EI_CLASS] != ELFCLASS64 || eh->e_machine != EM_AARCH64) return nullptr;
    const Elf64_Phdr* ph = reinterpret_cast<const Elf64_Phdr*>(base + eh->e_phoff);
    uintptr_t dyn = 0;
    for (int i = 0; i < eh->e_phnum; ++i)
        if (ph[i].p_type == PT_DYNAMIC) { dyn = base + ph[i].p_vaddr; break; }
    if (!dyn) return nullptr;
    uintptr_t symtab = 0, strtab = 0, strsz = 0;
    for (const Elf64_Dyn* d = reinterpret_cast<const Elf64_Dyn*>(dyn); d->d_tag != DT_NULL; ++d) {
        if (d->d_tag == DT_SYMTAB) symtab = base + d->d_un.d_ptr;
        else if (d->d_tag == DT_STRTAB) strtab = base + d->d_un.d_ptr;
        else if (d->d_tag == DT_STRSZ) strsz = d->d_un.d_val;
    }
    if (!symtab || !strtab || !strsz) return nullptr;
    for (int i = 0; ; ++i) {
        const Elf64_Sym* s = reinterpret_cast<const Elf64_Sym*>(symtab + i * sizeof(Elf64_Sym));
        if (s->st_name >= strsz) break;
        const char* name = reinterpret_cast<const char*>(strtab + s->st_name);
        if (std::strcmp(name, target) == 0 && s->st_value && s->st_shndx != SHN_UNDEF)
            return reinterpret_cast<void*>(base + s->st_value);
    }
    return nullptr;
}

/** GOT 是数据页：临时 RW 写 8 字节指针并恢复，不触碰任何代码页 */
static int write_got_slot(uintptr_t slot, void* value, void** old_value) {
    uintptr_t page = 0;
    size_t length = 0;
    char perms[8] = {0};
    if (!find_mapping(slot, &page, &length, perms)) return -1;
    bool orig_w = (perms[1] == 'w');
    bool orig_x = (perms[2] == 'x');
    int prot = PROT_READ | (orig_w ? PROT_WRITE : 0) | (orig_x ? PROT_EXEC : 0);
    if (!orig_w) {
        if (mprotect(reinterpret_cast<void*>(page), length, prot | PROT_WRITE) != 0) {
            LOGE("mprotect GOT RW failed @0x%zx errno=%d", page, errno);
            return -2;
        }
    }
    void* prev = *reinterpret_cast<void* volatile*>(slot);
    *reinterpret_cast<void* volatile*>(slot) = value;
    if (!orig_w) {
        if (mprotect(reinterpret_cast<void*>(page), length, prot) != 0)
            LOGW("restore GOT prot failed @0x%zx errno=%d", page, errno);
    }
    if (old_value) *old_value = prev;
    return 0;
}

static int do_patch(bool outgoing) {
    check_switches();
    if (g_disabled) return -9;
    if (g_diag_only) return -8;
    if (outgoing ? g_outgoing_patched : g_patched) return 0;

    uintptr_t base = find_module_base();
    if (!base) {
        LOGI("%s not loaded yet", LIB_TARGET);
        return 1;
    }
    LOGI("%s base=0x%zx (outgoing=%d)", LIB_TARGET, base, outgoing ? 1 : 0);

    constexpr int MAX_SLOTS = 32;
    uintptr_t got[MAX_SLOTS];
    const char* names[MAX_SLOTS];
    int kinds[MAX_SLOTS];
    int n = collect_got_slots(base, outgoing, got, names, kinds, MAX_SLOTS);
    LOGI("collect_got_slots -> %d", n);
    if (n <= 0) return -3;

    int fail = 0;
    for (int i = 0; i < n; ++i) {
        void* repl = (kinds[i] == 2) ? reinterpret_cast<void*>(&norecall_ret_zero)
                                     : reinterpret_cast<void*>(&norecall_void_noop);
        void* prev = nullptr;
        int rc = write_got_slot(got[i], repl, &prev);
        if (rc == 0 && prev == repl) continue; // 已打过补丁，幂等跳过
        if (rc == 0) {
            LOGI("GOT HOOK %s @0x%zx : %p -> %p (kind=%d)", names[i], got[i], prev, repl, kinds[i]);
        } else {
            LOGE("GOT HOOK FAILED %s @0x%zx rc=%d", names[i], got[i], rc);
            ++fail;
        }
    }

    if (!outgoing && fail == 0 && !g_inline_hooked) {
        // 两个 native->Dart 回调的地址在 initializeDartApi 时已被保存为函数指针副本，GOT 不可达。
        // 其入口前 16 字节均非 PC 相对指令，可直接安装 16 字节 inline hook + trampoline。
        void* addr_u = find_symbol_addr(base, SYM_UNIFIED_CB[0]);
        void* addr_e = find_symbol_addr(base, SYM_EVENT_CB[0]);
        void* tramp_u = addr_u ? install_inline_hook(addr_u, reinterpret_cast<void*>(&norecall_unified_cb)) : nullptr;
        void* tramp_e = addr_e ? install_inline_hook(addr_e, reinterpret_cast<void*>(&norecall_event_cb)) : nullptr;
        if (tramp_u) {
            g_orig_unified = reinterpret_cast<UnifiedCallbackFn>(tramp_u);
            LOGI("INLINE HOOK OK %s @%p -> trampoline=%p", SYM_UNIFIED_CB[0], addr_u, tramp_u);
        } else {
            LOGE("INLINE HOOK FAILED %s", SYM_UNIFIED_CB[0]);
            ++fail;
        }
        if (tramp_e) {
            g_orig_event = reinterpret_cast<EventCallbackFn>(tramp_e);
            LOGI("INLINE HOOK OK %s @%p -> trampoline=%p", SYM_EVENT_CB[0], addr_e, tramp_e);
        } else {
            LOGE("INLINE HOOK FAILED %s", SYM_EVENT_CB[0]);
            ++fail;
        }
        if (g_orig_unified && g_orig_event) g_inline_hooked = true;
    }

    if (fail == 0) {
        if (outgoing) g_outgoing_patched = true;
        else g_patched = true;
        LOGI("PATCH OK: %d GOT slots + 2 Dart callback inline hooks", n);
    }
    return fail;
}

extern "C" JNIEXPORT jint JNICALL
Java_com_github_norecall_NativeBridge_tryPatch(JNIEnv*, jclass) {
    return do_patch(false);
}

extern "C" JNIEXPORT jint JNICALL
Java_com_github_norecall_NativeBridge_blockOutgoing(JNIEnv*, jclass, jboolean enable) {
    if (!enable) return 0;
    return do_patch(true);
}
