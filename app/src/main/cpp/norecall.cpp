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

// native -> Dart 的两个出口：撤回本质是服务端把消息 status 同步为 5。
// 在这两个出口把原消息 status 中和为 0 并追加「（这是被撤回）」保留原文，
// 同时注入一条 status 仍为 5 的派生提示消息，让「已撤回一条消息」照常显示。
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

static size_t find_bytes(const char* s, size_t start, size_t end,
                         const char* needle, size_t nlen) {
    if (end - start < nlen) return NONE;
    for (size_t i = start; i + nlen <= end; ++i) {
        if (s[i] == needle[0] && std::memcmp(s + i, needle, nlen) == 0) return i;
    }
    return NONE;
}

static bool contains_bytes(const char* s, size_t start, size_t end,
                           const char* needle, size_t nlen) {
    return find_bytes(s, start, end, needle, nlen) != NONE;
}

/**
 * 在 msg.content 的内层 JSON 字符串里定位应插入「（这是被撤回）」的偏移：
 * - msgType 1（文本）：\"content\":\"<TEXT>\" 的结束引号前（追加在正文末尾）
 * - msgType 6（文件）：\"name\":\"<FILENAME>.<EXT>\" 的扩展名点号前（保留扩展名，不影响下载/打开）
 * - 其他类型（图片 msgType 3、视频、语音等）：一律返回 NONE，
 *   由紧跟原消息的非持久化伴随文本标记「（这是被撤回）」兜底，
 *   因为这类气泡只渲染缩略图/播放器，不展示 content.name 等元数据字段。
 */
static size_t find_inner_mark_insert(const char* s, size_t start, size_t end, int msg_type) {
    static constexpr char CONTENT_PAT[] = "\\\"content\\\":\\\"";
    static constexpr char NAME_PAT[] = "\\\"name\\\":\\\"";
    constexpr size_t CONTENT_LEN = sizeof(CONTENT_PAT) - 1; // 14
    constexpr size_t NAME_LEN = sizeof(NAME_PAT) - 1;       // 11
    if (msg_type != 1 && msg_type != 6) return NONE;
    if (contains_bytes(s, start, end, RECALL_MARK, RECALL_MARK_LEN)) return NONE;

    if (msg_type == 1) for (size_t p = start; p + CONTENT_LEN <= end; ++p) {
        if (std::memcmp(s + p, CONTENT_PAT, CONTENT_LEN) != 0) continue;
        size_t j = p + CONTENT_LEN;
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

    if (msg_type == 6) for (size_t p = start; p + NAME_LEN <= end; ++p) {
        if (std::memcmp(s + p, NAME_PAT, NAME_LEN) != 0) continue;
        size_t j = p + NAME_LEN;
        size_t dot = NONE;
        while (j < end) {
            if (s[j] == '\\') {
                if (j + 1 < end && s[j + 1] == '"') {
                    size_t k = skip_json_ws(s, j + 2, end);
                    if (k >= end || s[k] == ',' || s[k] == '}') {
                        if (dot != NONE && dot > p + NAME_LEN && dot + 1 < j && j - dot <= 9) {
                            bool ext_ok = true;
                            for (size_t t = dot + 1; t < j; ++t) {
                                char ch = s[t];
                                if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                                      (ch >= '0' && ch <= '9'))) {
                                    ext_ok = false;
                                    break;
                                }
                            }
                            if (ext_ok) return dot;
                        }
                        return NONE;
                    }
                    j += 2;
                    continue;
                }
                if (j + 1 < end && s[j + 1] == '.') dot = j + 1;
                j += (j + 1 < end) ? 2 : 1;
                continue;
            }
            if (s[j] == '.') dot = j;
            ++j;
        }
    }
    return NONE;
}

// 撤回提示消息的固定派生 ID 后缀：保证同一原消息不会产生多条提示
static constexpr char TIP_ID_SUFFIX[] = "_norecall_tip";
static constexpr size_t TIP_ID_SUFFIX_LEN = sizeof(TIP_ID_SUFFIX) - 1;
// 无可读文件名的附件（图片等） companion 文本标记的固定派生 ID 后缀
static constexpr char MARK_ID_SUFFIX[] = "_norecall_mark";
static constexpr size_t MARK_ID_SUFFIX_LEN = sizeof(MARK_ID_SUFFIX) - 1;

/** 在 JSON 对象副本里按 key 找到其字符串值的起止下标（不含引号） */
static bool find_str_value(const char* s, size_t len, const char* key,
                           size_t* val_s, size_t* val_e) {
    size_t klen = std::strlen(key);
    for (size_t i = 0; i + klen + 2 < len; ++i) {
        if (s[i] != '"' || std::memcmp(s + i + 1, key, klen) != 0 || s[i + 1 + klen] != '"')
            continue;
        size_t k = skip_json_ws(s, i + klen + 2, len);
        if (k >= len || s[k] != ':') continue;
        size_t v = skip_json_ws(s, k + 1, len);
        if (v >= len || s[v] != '"') continue;
        size_t ve = find_string_end(s, v + 1, len);
        if (ve == NONE) return false;
        *val_s = v + 1;
        *val_e = ve;
        return true;
    }
    return false;
}

/**
 * 克隆一条 status:5 的消息作为派生消息：
 * - tip：status 保持 5，触发 App 原生「已撤回一条消息」提示
 * - as_text_mark：改造成一条文本消息（内容为「（这是被撤回）」），
 *   用于图片等没有可读文件名、无法在附件卡片上直接追加后缀的消息
 * 共同点：msgId 追加固定派生后缀（幂等）、msgTime 顺延、meta.persistent 置 false
 */
static char* build_derived_message(const char* s, size_t start, size_t end,
                                   const char* suffix, size_t suffix_len,
                                   bool as_text_mark, int time_delta) {
    size_t len = end - start + 1;
    char* c = static_cast<char*>(std::malloc(len + 256));
    if (!c) return nullptr;
    std::memcpy(c, s + start, len);
    c[len] = '\0';

    size_t ms, me;
    if (!find_str_value(c, len, "msgId", &ms, &me)) { std::free(c); return nullptr; }
    if (me >= ms && me - ms >= suffix_len &&
        std::memcmp(c + me - suffix_len, suffix, suffix_len) == 0) {
        std::free(c); return nullptr; // 已是派生消息
    }
    std::memmove(c + me + suffix_len, c + me, len - me + 1);
    std::memcpy(c + me, suffix, suffix_len);
    len += suffix_len;

    if (as_text_mark) {
        char markval[128];
        int mn = std::snprintf(markval, sizeof(markval),
            "{\\\"content\\\":\\\"%s\\\",\\\"contentZhTw\\\":\\\"\\\",\\\"contentEnUs\\\":\\\"\\\",\\\"properties\\\":{}}",
            RECALL_MARK);
        size_t cs, ce;
        if (mn > 0 && find_str_value(c, len, "content", &cs, &ce)) {
            size_t mvlen = static_cast<size_t>(mn);
            std::memmove(c + cs + mvlen, c + ce, len - ce + 1);
            std::memcpy(c + cs, markval, mvlen);
            len += mvlen - (ce - cs);
        }
        // msgType 改为 1（文本）
        char* tp = std::strstr(c, "\"msgType\"");
        if (tp) {
            size_t v = skip_json_ws(c, static_cast<size_t>(tp - c) + 9, len);
            if (v < len && c[v] == ':') {
                v = skip_json_ws(c, v + 1, len);
                if (v < len && c[v] >= '0' && c[v] <= '9') {
                    size_t ve = v + 1;
                    while (ve < len && c[ve] >= '0' && c[ve] <= '9') ++ve;
                    c[v] = '1';
                    if (ve > v + 1) {
                        std::memmove(c + v + 1, c + ve, len - ve + 1);
                        len -= ve - v - 1;
                    }
                }
            }
        }
        // status 改为 0（正常显示标记文本）
        char* sp = std::strstr(c, "\"status\"");
        if (sp) {
            size_t v = skip_json_ws(c, static_cast<size_t>(sp - c) + 8, len);
            if (v < len && c[v] == ':') {
                v = skip_json_ws(c, v + 1, len);
                if (v < len && c[v] >= '0' && c[v] <= '9') c[v] = '0';
            }
        }
    }

    static constexpr char TIME_KEY[] = "\"msgTime\"";
    for (size_t i = 0; i + sizeof(TIME_KEY) - 1 < len; ++i) {
        if (std::memcmp(c + i, TIME_KEY, sizeof(TIME_KEY) - 1) != 0) continue;
        size_t v = skip_json_ws(c, i + sizeof(TIME_KEY) - 1, len);
        if (v >= len || c[v] != ':') continue;
        v = skip_json_ws(c, v + 1, len);
        if (v >= len || c[v] < '0' || c[v] > '9') continue;
        size_t ve = v;
        while (ve < len && c[ve] >= '0' && c[ve] <= '9') ++ve;
        unsigned long long t = 0;
        for (size_t j = v; j < ve; ++j) t = t * 10 + static_cast<unsigned>(c[j] - '0');
        char num[32];
        int n = std::snprintf(num, sizeof(num), "%llu", t + static_cast<unsigned>(time_delta));
        if (n > 0 && static_cast<size_t>(n) == ve - v) {
            std::memcpy(c + v, num, n);
        } else if (n > 0) {
            std::memmove(c + v + n, c + ve, len - ve + 1);
            std::memcpy(c + v, num, n);
            len += static_cast<size_t>(n) - (ve - v);
        }
        break;
    }

    static constexpr char PERSIST_OLD[] = "\"persistent\":true";
    static constexpr char PERSIST_NEW[] = "\"persistent\":false";
    char* pp = std::strstr(c, PERSIST_OLD);
    if (pp) {
        std::memmove(pp + sizeof(PERSIST_NEW) - 1, pp + sizeof(PERSIST_OLD) - 1,
                     len - static_cast<size_t>(pp - c) - (sizeof(PERSIST_OLD) - 1) + 1);
        std::memcpy(pp, PERSIST_NEW, sizeof(PERSIST_NEW) - 1);
        len += sizeof(PERSIST_NEW) - sizeof(PERSIST_OLD);
    }
    return c;
}

/**
 * 对 onEventCallback / onUnifiedCallback 的 JSON：
 * 1) 把原消息对象的 "status":5 改成 "status":0；
 * 2) 在原消息 content 内层 JSON 的 "content" 文本末尾追加「（这是被撤回）」；
 * 3) 在同一数组内紧跟原消息插入一条派生提示消息（status 仍为 5），
 *    使 App 原有的「已撤回一条消息」提示也能同时显示；
 * 4) 若回调是单个消息对象（不在数组里）且原消息需要伴随文本标记，
 *    把该非持久化文本标记通过 out_companion 输出，由回调层紧接原消息再投递一次。
 * 纯字节级结构扫描 + 定点编辑，不重建 JSON、不引入 C++ STL，且幂等。
 */
static char* neutralize_recalled_status(const char* content, int* out_marks, int* out_tips,
                                        char** out_companion = nullptr) {
    if (out_marks) *out_marks = 0;
    if (out_tips) *out_tips = 0;
    if (out_companion) *out_companion = nullptr;
    if (!content) return nullptr;
    if (!std::strstr(content, "\"status\"")) return nullptr;
    if (!std::strstr(content, "\"msgId\"") &&
        !std::strstr(content, "\"msgs\"") &&
        !std::strstr(content, "msgId:")) return nullptr;

    size_t len = std::strlen(content);
    constexpr int MAX_EDITS = 128;
    constexpr int MAX_CLONES = 32;
    // op: 0 = status 5→0, 1 = 插入 RECALL_MARK, 2 = 删除旧版写在 name 里的 RECALL_MARK
    struct Edit { size_t pos; int op; };
    Edit edits[MAX_EDITS];
    int n_edits = 0;

    struct Clone { size_t pos; char* data; bool is_mark; };
    Clone clones[MAX_CLONES];
    int n_clones = 0;

    struct Obj {
        size_t obj_start, obj_end;
        size_t status_pos, content_s, content_e;
        bool in_array, is_tip;
        int msg_type;
        bool from_last_msg;
    };
    Obj stack[32];
    char containers[32];
    int depth = 0;
    bool pending_last_msg = false;

    size_t i = 0;
    while (i < len) {
        char c = content[i];
        if (c == '{') {
            if (depth < 32) {
                bool in_arr = (depth > 0 && containers[depth - 1] == '[');
                containers[depth] = '{';
                stack[depth++] = {i, NONE, NONE, NONE, NONE, in_arr, false, 0, pending_last_msg};
                pending_last_msg = false;
            }
            ++i;
            continue;
        }
        if (c == '[') {
            if (depth < 32) containers[depth++] = '[';
            ++i;
            continue;
        }
        if (c == '}' || c == ']') {
            if (depth > 0 && containers[depth - 1] == '{') {
                Obj o = stack[--depth];
                o.obj_end = i;
                if (!o.is_tip && n_edits + 3 <= MAX_EDITS) {
                    bool has_status5 = (o.status_pos != NONE);
                    size_t legacy_pos = NONE;
                    // 一次性迁移：旧版把标记写进图片/视频的 name，剥离后改用伴随文本标记
                    if (!o.from_last_msg && o.msg_type != 1 && o.msg_type != 6 &&
                        o.content_s != NONE) {
                        legacy_pos = find_bytes(content, o.content_s, o.content_e,
                                                RECALL_MARK, RECALL_MARK_LEN);
                    }
                    if (has_status5 || legacy_pos != NONE) {
                        if (has_status5) edits[n_edits++] = {o.status_pos, 0};
                        bool has_mark = false;
                        if (o.content_s != NONE) {
                            size_t ins = find_inner_mark_insert(content, o.content_s, o.content_e,
                                                                o.msg_type);
                            if (ins != NONE) {
                                edits[n_edits++] = {ins, 1};
                                has_mark = true;
                            }
                        }
                        if (legacy_pos != NONE) edits[n_edits++] = {legacy_pos, 2};
                        bool need_companion = !has_mark;
                        if (o.in_array && n_clones + 2 <= MAX_CLONES) {
                            // 先放 tip、再放 companion：同位置插入时 companion 会排在 tip 前面
                            // 仅 status:5 的撤回原消息需要派生提示；旧标记迁移只补 companion
                            if (has_status5) {
                                char* tdata = build_derived_message(content, o.obj_start, o.obj_end,
                                    TIP_ID_SUFFIX, TIP_ID_SUFFIX_LEN, false, need_companion ? 2 : 1);
                                if (tdata) clones[n_clones++] = {o.obj_end + 1, tdata, false};
                            }
                            if (need_companion) {
                                char* mdata = build_derived_message(content, o.obj_start, o.obj_end,
                                    MARK_ID_SUFFIX, MARK_ID_SUFFIX_LEN, true, 1);
                                if (mdata) clones[n_clones++] = {o.obj_end + 1, mdata, true};
                            }
                        } else if (!o.in_array && !o.from_last_msg && need_companion &&
                                   out_companion && !*out_companion) {
                            // 单对象回调无法就地插入数组元素，改为回调层紧接原消息二次投递；
                            // 会话列表的 lastMsg 摘要不参与（避免把消息对象塞进会话列表回调）
                            *out_companion = build_derived_message(content, o.obj_start, o.obj_end,
                                MARK_ID_SUFFIX, MARK_ID_SUFFIX_LEN, true, 1);
                        }
                    }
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
                bool is_msgid = (e - s == 5 && std::memcmp(content + s, "msgId", 5) == 0);
                bool is_msgtype = (e - s == 7 && std::memcmp(content + s, "msgType", 7) == 0);
                bool is_lastmsg = (e - s == 7 && std::memcmp(content + s, "lastMsg", 7) == 0);
                if (is_lastmsg && v < len && content[v] == '{') pending_last_msg = true;
                if (is_msgtype && v < len && content[v] >= '0' && content[v] <= '9' &&
                    depth > 0 && containers[depth - 1] == '{') {
                    int mt = 0;
                    size_t ve = v;
                    while (ve < len && content[ve] >= '0' && content[ve] <= '9') {
                        if (mt < 100000) mt = mt * 10 + (content[ve] - '0');
                        ++ve;
                    }
                    stack[depth - 1].msg_type = mt;
                }
                if (is_msgid && v < len && content[v] == '"' &&
                    depth > 0 && containers[depth - 1] == '{') {
                    size_t ve = find_string_end(content, v + 1, len);
                    if (ve != NONE) {
                        if (ve >= v + 1 + TIP_ID_SUFFIX_LEN &&
                            std::memcmp(content + ve - TIP_ID_SUFFIX_LEN,
                                        TIP_ID_SUFFIX, TIP_ID_SUFFIX_LEN) == 0)
                            stack[depth - 1].is_tip = true;
                        if (ve >= v + 1 + MARK_ID_SUFFIX_LEN &&
                            std::memcmp(content + ve - MARK_ID_SUFFIX_LEN,
                                        MARK_ID_SUFFIX, MARK_ID_SUFFIX_LEN) == 0)
                            stack[depth - 1].is_tip = true;
                    }
                }
                if (is_status && v < len && content[v] == '5') {
                    size_t r = skip_json_ws(content, v + 1, len);
                    if (r < len && (content[r] == ',' || content[r] == '}' || content[r] == ']') &&
                        depth > 0 && containers[depth - 1] == '{' &&
                        stack[depth - 1].status_pos == NONE) {
                        stack[depth - 1].status_pos = v;
                    }
                } else if (is_content && v < len && content[v] == '"' &&
                           depth > 0 && containers[depth - 1] == '{') {
                    size_t ve = find_string_end(content, v + 1, len);
                    if (ve != NONE && stack[depth - 1].content_s == NONE) {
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
    if (n_edits == 0) {
        for (int j = 0; j < n_clones; ++j) std::free(clones[j].data);
        if (out_companion && *out_companion) { std::free(*out_companion); *out_companion = nullptr; }
        return nullptr;
    }

    int n_marks = 0;
    for (int j = 0; j < n_edits; ++j) if (edits[j].op == 1) ++n_marks;
    for (int j = 0; j < n_clones; ++j) if (clones[j].is_mark) ++n_marks;
    if (out_companion && *out_companion) ++n_marks;

    size_t cap = len + static_cast<size_t>(n_marks) * RECALL_MARK_LEN + 1;
    for (int j = 0; j < n_clones; ++j) cap += std::strlen(clones[j].data) + 1;
    char* buf = static_cast<char*>(std::malloc(cap));
    if (!buf) {
        for (int j = 0; j < n_clones; ++j) std::free(clones[j].data);
        return nullptr;
    }
    std::memcpy(buf, content, len + 1);

    // 编辑按位置升序排序，然后从后往前应用，前面的偏移不受影响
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
        if (edits[j].op == 1) {
            std::memmove(buf + p + RECALL_MARK_LEN, buf + p, len - p + 1);
            std::memcpy(buf + p, RECALL_MARK, RECALL_MARK_LEN);
            len += RECALL_MARK_LEN;
            for (int c = 0; c < n_clones; ++c)
                if (clones[c].pos > p) clones[c].pos += RECALL_MARK_LEN;
        } else if (edits[j].op == 2) {
            if (p + RECALL_MARK_LEN > len) continue;
            std::memmove(buf + p, buf + p + RECALL_MARK_LEN, len - p - RECALL_MARK_LEN + 1);
            len -= RECALL_MARK_LEN;
            for (int c = 0; c < n_clones; ++c)
                if (clones[c].pos > p) clones[c].pos -= RECALL_MARK_LEN;
        } else {
            buf[p] = '0';
        }
    }

    // 克隆按插入点降序稳定排序，避免影响前面的偏移且同位置保持 tip→companion 顺序
    for (int j = 1; j < n_clones; ++j) {
        Clone key = clones[j];
        int k = j - 1;
        while (k >= 0 && clones[k].pos < key.pos) {
            clones[k + 1] = clones[k];
            --k;
        }
        clones[k + 1] = key;
    }
    for (int j = 0; j < n_clones; ++j) {
        size_t p = clones[j].pos;
        size_t clen = std::strlen(clones[j].data);
        if (p > len || p == NONE) { std::free(clones[j].data); continue; }
        std::memmove(buf + p + 1 + clen, buf + p, len - p + 1);
        buf[p] = ',';
        std::memcpy(buf + p + 1, clones[j].data, clen);
        len += clen + 1;
        std::free(clones[j].data);
    }
    if (out_marks) *out_marks = n_marks;
    if (out_tips) *out_tips = n_clones + ((out_companion && *out_companion) ? 1 : 0);
    return buf;
}

__attribute__((noinline, used))
static void norecall_unified_cb(const char* result, const char* content, void* extra) {
    if (!g_orig_unified) return;
    int calls = __atomic_add_fetch(&g_unified_calls, 1, __ATOMIC_RELAXED);
    if (calls <= 2)
        LOGI("UNIFIED CB ENTER #%d content_len=%zu", calls, content ? std::strlen(content) : 0);
    int marks = 0, tips = 0;
    char* companion = nullptr;
    char* buf = neutralize_recalled_status(content, &marks, &tips, &companion);
    int cnt = 0;
    if (buf) {
        cnt = __atomic_add_fetch(&g_neutralized, 1, __ATOMIC_RELAXED);
        if (cnt <= 5 || cnt % 20 == 0 || companion)
            LOGI("NEUTRALIZED+MARKED+TIP marks=%d tips=%d companion=%d in onUnifiedCallback (count=%d)",
                 marks, tips, companion ? 1 : 0, cnt);
    }
    g_orig_unified(result, buf ? buf : content, extra);
    if (companion) {
        // 单对象回调无法就地扩展数组，紧接原消息再投递一次非持久化文本标记
        g_orig_unified(result, companion, extra);
        std::free(companion);
    }
    if (buf) std::free(buf);
}

__attribute__((noinline, used))
static void norecall_event_cb(const char* content, void* extra) {
    if (!g_orig_event) return;
    int calls = __atomic_add_fetch(&g_event_calls, 1, __ATOMIC_RELAXED);
    if (calls <= 2)
        LOGI("EVENT CB ENTER #%d len=%zu", calls, content ? std::strlen(content) : 0);
    int marks = 0, tips = 0;
    char* companion = nullptr;
    char* buf = neutralize_recalled_status(content, &marks, &tips, &companion);
    int cnt = 0;
    if (buf) {
        cnt = __atomic_add_fetch(&g_neutralized, 1, __ATOMIC_RELAXED);
        if (cnt <= 5 || cnt % 20 == 0 || companion)
            LOGI("NEUTRALIZED+MARKED+TIP marks=%d tips=%d companion=%d in onEventCallback (count=%d)",
                 marks, tips, companion ? 1 : 0, cnt);
    }
    g_orig_event(buf ? buf : content, extra);
    if (companion) {
        g_orig_event(companion, extra);
        std::free(companion);
    }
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
