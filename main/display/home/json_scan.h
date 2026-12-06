#pragma once

// json_scan —— 零树 JSON 提取(不建 cJSON 节点树)。
// 用在"响应不大但字段多、cJSON 树超过空闲堆"的场合:金融自选 15 条×10
// 字段,cJSON 树 ~13KB,与 C3 整机空闲堆同量级,堆稍紧即解析失败
// (2026-12-06 排查"自选拉取失败"实锤)。
// 纯标准库(可宿主机单测),输入须以 NUL 结尾(遇 NUL 即停,不读出缓冲)。
// 支持:对象/数组遍历、\uXXXX(含代理对)→UTF-8、常规转义、空白容忍
// (Python json.dumps 默认的"冒号后带空格"与紧凑格式都可)。
// 不支持:注释、单引号、尾逗号。

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace json_scan {

inline constexpr size_t kKeyCap = 24;   // 成员 key 缓冲(超长截断,始终含 NUL)

inline const char* SkipWs(const char* p) {
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') ++p;
    return p;
}

// 追加一个码点的 UTF-8;放不下整字符则截断(不切半个字符,给结尾 NUL 留位)
inline void PutUtf8(char* out, size_t cap, size_t& n, uint32_t cp) {
    char tmp[4];
    size_t len;
    if (cp < 0x80) {
        tmp[0] = (char)cp;
        len = 1;
    } else if (cp < 0x800) {
        tmp[0] = (char)(0xC0 | (cp >> 6));
        tmp[1] = (char)(0x80 | (cp & 0x3F));
        len = 2;
    } else if (cp < 0x10000) {
        tmp[0] = (char)(0xE0 | (cp >> 12));
        tmp[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        tmp[2] = (char)(0x80 | (cp & 0x3F));
        len = 3;
    } else {
        tmp[0] = (char)(0xF0 | (cp >> 18));
        tmp[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        tmp[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        tmp[3] = (char)(0x80 | (cp & 0x3F));
        len = 4;
    }
    if (n + len < cap) {
        memcpy(out + n, tmp, len);
        n += len;
    }
}

inline bool Hex4(const char* p, uint32_t* v) {
    uint32_t r = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        r <<= 4;
        if (c >= '0' && c <= '9') r |= (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') r |= (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') r |= (uint32_t)(c - 'A' + 10);
        else return false;
    }
    *v = r;
    return true;
}

// p 停在开引号处;字符串解码写入 out(cap 字节,始终结尾 NUL,超长按字符截断)。
// 返回闭引号后的指针;格式错返回 nullptr(out 内容不可用)。
inline const char* ScanString(const char* p, char* out, size_t cap) {
    if (cap == 0 || *p != '"') return nullptr;
    ++p;
    size_t n = 0;
    out[0] = '\0';
    while (*p != '\0' && *p != '"') {
        if (*p != '\\') {
            // 原样 UTF-8(逐码点拷贝,截断不切碎多字节字符);非法序列按单字节透传
            const unsigned char b0 = (unsigned char)*p;
            size_t len = b0 < 0x80 ? 1 : (b0 & 0xE0) == 0xC0 ? 2 : (b0 & 0xF0) == 0xE0 ? 3
                        : (b0 & 0xF8) == 0xF0 ? 4 : 0;
            if (len <= 1) {
                PutUtf8(out, cap, n, b0);
                ++p;
                continue;
            }
            uint32_t cp = (uint32_t)(b0 & (0xFF >> (len + 1)));
            bool ok = true;
            for (size_t i = 1; i < len; i++) {
                // 续字节非法(含提前出现的 NUL/引号):放弃这个码点,按单字节透传首字节
                if (((unsigned char)p[i] & 0xC0) != 0x80) {
                    ok = false;
                    break;
                }
                cp = (cp << 6) | ((unsigned char)p[i] & 0x3F);
            }
            if (!ok) {
                PutUtf8(out, cap, n, b0);
                ++p;
                continue;
            }
            PutUtf8(out, cap, n, cp);
            p += len;
            continue;
        }
        ++p;   // 跳过反斜杠
        char e = *p++;
        uint32_t cp;
        switch (e) {
            case 'u': {
                if (!Hex4(p, &cp)) return nullptr;
                p += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF && p[0] == '\\' && p[1] == 'u') {
                    // 代理对
                    uint32_t lo;
                    if (!Hex4(p + 2, &lo)) return nullptr;
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        p += 6;
                    }
                }
                break;
            }
            case '\0': return nullptr;
            case 'b': cp = '\b'; break;
            case 'f': cp = '\f'; break;
            case 'n': cp = '\n'; break;
            case 'r': cp = '\r'; break;
            case 't': cp = '\t'; break;
            default: cp = (unsigned char)e; break;   // \" \\ \/ 及未知转义取字面
        }
        PutUtf8(out, cap, n, cp);
    }
    if (*p != '"') return nullptr;
    out[n] = '\0';
    return p + 1;
}

// 不解码地跳过一个字符串字面量(p 停在开引号)。返回闭引号后的指针,失败 nullptr。
inline const char* SkipRawString(const char* p) {
    ++p;
    while (*p != '\0' && *p != '"') {
        if (*p == '\\' && p[1] != '\0') ++p;
        ++p;
    }
    return *p == '"' ? p + 1 : nullptr;
}

// p 指向值首字符;返回整个值之后的位置,格式错返回 nullptr。
inline const char* SkipValue(const char* p) {
    p = SkipWs(p);
    if (*p == '"') return SkipRawString(p);
    if (*p == '{' || *p == '[') {
        int depth = 0;
        while (*p != '\0') {
            if (*p == '"') {
                p = SkipRawString(p);
                if (p == nullptr) return nullptr;
                continue;
            }
            if (*p == '{' || *p == '[') {
                ++depth;
            } else if (*p == '}' || *p == ']') {
                if (--depth == 0) return p + 1;
            }
            ++p;
        }
        return nullptr;
    }
    // 数字 / true / false / null
    const char* s = p;
    while ((*p >= '0' && *p <= '9') || *p == '-' || *p == '+' || *p == '.' || *p == 'e' ||
           *p == 'E' || (*p >= 'a' && *p <= 'z')) {
        ++p;
    }
    return p > s ? p : nullptr;
}

struct ObjIter {
    const char* p;   // 下一个成员的位置
    char key[kKeyCap];
};

// p 指向 '{'。
inline bool ObjBegin(ObjIter* it, const char* p) {
    p = SkipWs(p);
    if (*p != '{') return false;
    it->p = p + 1;
    it->key[0] = '\0';
    return true;
}

// 取下一个成员:key → it->key,值首字符 → *val。成员用尽或格式错返回 false。
inline bool ObjNext(ObjIter* it, const char** val) {
    const char* p = SkipWs(it->p);
    if (*p == '}') return false;
    if (*p == ',') p = SkipWs(p + 1);
    p = ScanString(p, it->key, sizeof(it->key));
    if (p == nullptr) return false;
    p = SkipWs(p);
    if (*p != ':') return false;
    p = SkipWs(p + 1);
    const char* end = SkipValue(p);
    if (end == nullptr) return false;
    *val = p;
    it->p = end;
    return true;
}

struct ArrIter {
    const char* p;   // 下一个元素的位置
};

// p 指向 '['。
inline bool ArrBegin(ArrIter* it, const char* p) {
    p = SkipWs(p);
    if (*p != '[') return false;
    it->p = p + 1;
    return true;
}

// 取下一个元素:元素首字符 → *val。元素用尽或格式错返回 false。
inline bool ArrNext(ArrIter* it, const char** val) {
    const char* p = SkipWs(it->p);
    if (*p == ']') return false;
    if (*p == ',') p = SkipWs(p + 1);
    const char* end = SkipValue(p);
    if (end == nullptr) return false;
    *val = p;
    it->p = end;
    return true;
}

// 在对象里(p 指向 '{')按 key 找成员,返回值首字符;找不到返回 nullptr。
inline const char* Find(const char* obj, const char* key) {
    ObjIter it;
    if (!ObjBegin(&it, obj)) return nullptr;
    const char* v;
    while (ObjNext(&it, &v)) {
        if (strcmp(it.key, key) == 0) return v;
    }
    return nullptr;
}

}   // namespace json_scan
