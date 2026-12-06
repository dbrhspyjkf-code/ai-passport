#pragma once

// finance_parse.h —— 金融三 tab 响应解析(零树,配合 json_scan.h)。
// 从 finance_app.cc 抽成纯函数:宿主机可直接拿真实响应单测。
//   指数/市场:{"ok":true,"items":[{"name","price"|"value"(字符串),"pct"?,"chg"?}]}
//   自选:    {"count":N,"items":[{"code","name","price"(数字),"chg","pchg",...}],"ts",...}
// 显示语义沿用旧 cJSON 版:自选 value=price(两位小数)、pct=chg;
// 其余 value=price(无则 value)、pct 非 0 取 pct 否则取 chg。
// 空结果/缺 items 视为失败(调用方显示"获取失败")。

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "json_scan.h"

struct FinItem {
    std::string name;
    std::string value;   // 价格/点位(显示就绪字符串)
    float pct = 0.0f;
};

inline constexpr size_t kFinMaxItems = 40;   // 条数上限(护住列表内存)

inline bool FinanceParseItems(const char* body, bool portfolio_style, std::vector<FinItem>* out) {
    out->clear();
    const char* items = json_scan::Find(body, "items");
    if (items == nullptr) return false;
    json_scan::ArrIter arr;
    if (!json_scan::ArrBegin(&arr, items)) return false;

    char name[96];
    char value[32];
    const char* elem = nullptr;
    while (out->size() < kFinMaxItems && json_scan::ArrNext(&arr, &elem)) {
        json_scan::ObjIter it;
        if (!json_scan::ObjBegin(&it, elem)) continue;   // 非对象元素:跳过
        bool has_name = false;
        double chg = 0.0, pct = 0.0;
        value[0] = '\0';
        const char* val = nullptr;
        while (json_scan::ObjNext(&it, &val)) {
            if (strcmp(it.key, "name") == 0) {
                has_name = json_scan::ScanString(val, name, sizeof(name)) != nullptr;
            } else if (strcmp(it.key, "price") == 0) {
                if (*val == '"') {
                    json_scan::ScanString(val, value, sizeof(value));
                } else if ((*val >= '0' && *val <= '9') || *val == '-') {   // 数字;null/true 等忽略
                    snprintf(value, sizeof(value), "%.2f", strtod(val, nullptr));
                }
            } else if (strcmp(it.key, "value") == 0) {
                if (value[0] == '\0') json_scan::ScanString(val, value, sizeof(value));
            } else if (strcmp(it.key, "chg") == 0) {
                chg = strtod(val, nullptr);
            } else if (strcmp(it.key, "pct") == 0) {
                pct = strtod(val, nullptr);
            }
        }
        if (!has_name) continue;
        FinItem item;
        item.name = name;
        item.value = value;
        item.pct = (float)(portfolio_style ? chg : (pct != 0.0 ? pct : chg));
        out->push_back(std::move(item));
    }
    return !out->empty();
}
