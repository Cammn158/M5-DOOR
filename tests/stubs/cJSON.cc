#include "cJSON.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

char* dup_cstr(const char* s) {
    if (!s) return nullptr;
    size_t len = std::strlen(s);
    char* out = static_cast<char*>(std::malloc(len + 1));
    if (out) {
        std::memcpy(out, s, len + 1);
    }
    return out;
}

cJSON* new_item(int type) {
    cJSON* item = static_cast<cJSON*>(std::calloc(1, sizeof(cJSON)));
    if (item) {
        item->type = type;
    }
    return item;
}

void skip_ws(const char*& p) {
    while (*p != '\0' && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
        ++p;
    }
}

bool hex_val(char c, unsigned& out) {
    if (c >= '0' && c <= '9') { out = static_cast<unsigned>(c - '0'); return true; }
    if (c >= 'a' && c <= 'f') { out = static_cast<unsigned>(c - 'a' + 10); return true; }
    if (c >= 'A' && c <= 'F') { out = static_cast<unsigned>(c - 'A' + 10); return true; }
    return false;
}

bool parse_hex4(const char*& p, unsigned& out) {
    unsigned v = 0;
    for (int i = 0; i < 4; ++i) {
        unsigned d = 0;
        if (!p[i] || !hex_val(p[i], d)) return false;
        v = (v << 4) | d;
    }
    p += 4;
    out = v;
    return true;
}

void append_utf8(std::string& out, unsigned cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

bool parse_string(const char*& p, std::string& out) {
    out.clear();
    if (*p != '"') return false;
    ++p;
    while (*p != '\0') {
        unsigned char c = static_cast<unsigned char>(*p++);
        if (c == '"') return true;
        if (c < 0x20u) return false;
        if (c != '\\') {
            out.push_back(static_cast<char>(c));
            continue;
        }
        char esc = *p++;
        if (esc == '\0') return false;
        switch (esc) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u': {
                unsigned cp = 0;
                if (!parse_hex4(p, cp)) return false;
                if (cp >= 0xD800u && cp <= 0xDBFFu && p[0] == '\\' && p[1] == 'u') {
                    p += 2;
                    unsigned low = 0;
                    if (!parse_hex4(p, low) || low < 0xDC00u || low > 0xDFFFu) return false;
                    cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
                }
                append_utf8(out, cp);
                break;
            }
            default:
                return false;
        }
    }
    return false;
}

cJSON* parse_value(const char*& p);

cJSON* parse_array(const char*& p) {
    if (*p != '[') return nullptr;
    ++p;
    skip_ws(p);
    cJSON* arr = cJSON_CreateArray();
    if (!arr) return nullptr;
    if (*p == ']') {
        ++p;
        return arr;
    }
    while (*p != '\0') {
        cJSON* child = parse_value(p);
        if (!child) {
            cJSON_Delete(arr);
            return nullptr;
        }
        cJSON_AddItemToArray(arr, child);
        skip_ws(p);
        if (*p == ']') {
            ++p;
            return arr;
        }
        if (*p != ',') {
            cJSON_Delete(arr);
            return nullptr;
        }
        ++p;
        skip_ws(p);
    }
    cJSON_Delete(arr);
    return nullptr;
}

cJSON* parse_object(const char*& p) {
    if (*p != '{') return nullptr;
    ++p;
    skip_ws(p);
    cJSON* obj = cJSON_CreateObject();
    if (!obj) return nullptr;
    if (*p == '}') {
        ++p;
        return obj;
    }
    while (*p != '\0') {
        std::string key;
        if (!parse_string(p, key)) {
            cJSON_Delete(obj);
            return nullptr;
        }
        skip_ws(p);
        if (*p != ':') {
            cJSON_Delete(obj);
            return nullptr;
        }
        ++p;
        skip_ws(p);
        cJSON* val = parse_value(p);
        if (!val) {
            cJSON_Delete(obj);
            return nullptr;
        }
        cJSON_AddItemToObject(obj, key.c_str(), val);
        skip_ws(p);
        if (*p == '}') {
            ++p;
            return obj;
        }
        if (*p != ',') {
            cJSON_Delete(obj);
            return nullptr;
        }
        ++p;
        skip_ws(p);
    }
    cJSON_Delete(obj);
    return nullptr;
}

cJSON* parse_number(const char*& p) {
    char* end = nullptr;
    double val = std::strtod(p, &end);
    if (end == p) return nullptr;
    p = end;
    return cJSON_CreateNumber(val);
}

cJSON* parse_value(const char*& p) {
    skip_ws(p);
    if (*p == '\0') return nullptr;
    if (*p == '"') {
        std::string s;
        if (!parse_string(p, s)) return nullptr;
        return cJSON_CreateString(s.c_str());
    }
    if (*p == '{') return parse_object(p);
    if (*p == '[') return parse_array(p);
    if (std::strncmp(p, "true", 4) == 0 && !std::isalnum(static_cast<unsigned char>(p[4])) && p[4] != '_') {
        p += 4;
        return cJSON_CreateBool(1);
    }
    if (std::strncmp(p, "false", 5) == 0 && !std::isalnum(static_cast<unsigned char>(p[5])) && p[5] != '_') {
        p += 5;
        return cJSON_CreateBool(0);
    }
    if (std::strncmp(p, "null", 4) == 0 && !std::isalnum(static_cast<unsigned char>(p[4])) && p[4] != '_') {
        p += 4;
        return cJSON_CreateNull();
    }
    if (*p == '-' || std::isdigit(static_cast<unsigned char>(*p))) {
        return parse_number(p);
    }
    return nullptr;
}

void escape_and_append(std::string& out, const char* s) {
    out.push_back('"');
    if (s) {
        for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p; ++p) {
            unsigned char c = *p;
            switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20u) {
                        char buf[8];
                        std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                        out += buf;
                    } else {
                        out.push_back(static_cast<char>(c));
                    }
                    break;
            }
        }
    }
    out.push_back('"');
}

void print_value(const cJSON* item, std::string& out) {
    if (!item) {
        out += "null";
        return;
    }
    switch (item->type & 0xFF) {
        case cJSON_False: out += "false"; break;
        case cJSON_True: out += "true"; break;
        case cJSON_NULL: out += "null"; break;
        case cJSON_Number: {
            double d = item->valuedouble;
            if (!std::isfinite(d)) {
                out += "null";
            } else if (std::fabs(d - static_cast<double>(item->valueint)) <= 1e-12 &&
                       d >= -2147483648.0 && d <= 2147483647.0) {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%d", item->valueint);
                out += buf;
            } else {
                char buf[64];
                std::snprintf(buf, sizeof(buf), "%.15g", d);
                out += buf;
            }
            break;
        }
        case cJSON_String:
            escape_and_append(out, item->valuestring);
            break;
        case cJSON_Array: {
            out.push_back('[');
            bool first = true;
            for (const cJSON* c = item->child; c != nullptr; c = c->next) {
                if (!first) out.push_back(',');
                first = false;
                print_value(c, out);
            }
            out.push_back(']');
            break;
        }
        case cJSON_Object: {
            out.push_back('{');
            bool first = true;
            for (const cJSON* c = item->child; c != nullptr; c = c->next) {
                if (!first) out.push_back(',');
                first = false;
                escape_and_append(out, c->string ? c->string : "");
                out.push_back(':');
                print_value(c, out);
            }
            out.push_back('}');
            break;
        }
        default:
            out += "null";
            break;
    }
}

void append_child(cJSON* parent, cJSON* item) {
    if (!parent->child) {
        parent->child = item;
    } else {
        cJSON* tail = parent->child;
        while (tail->next) {
            tail = tail->next;
        }
        tail->next = item;
        item->prev = tail;
    }
}

}  // namespace

cJSON* cJSON_Parse(const char* value) {
    if (!value) return nullptr;
    const char* p = value;
    cJSON* root = parse_value(p);
    if (!root) return nullptr;
    skip_ws(p);
    if (*p != '\0') {
        cJSON_Delete(root);
        return nullptr;
    }
    return root;
}

char* cJSON_PrintUnformatted(const cJSON* item) {
    if (!item) return nullptr;
    std::string out;
    print_value(item, out);
    return dup_cstr(out.c_str());
}

void cJSON_Delete(cJSON* item) {
    while (item) {
        cJSON* next = item->next;
        if (item->child) {
            cJSON_Delete(item->child);
        }
        std::free(item->valuestring);
        std::free(item->string);
        std::free(item);
        item = next;
    }
}

void cJSON_free(void* object) {
    std::free(object);
}

cJSON* cJSON_CreateObject(void) { return new_item(cJSON_Object); }
cJSON* cJSON_CreateArray(void) { return new_item(cJSON_Array); }
cJSON* cJSON_CreateNull(void) { return new_item(cJSON_NULL); }
cJSON* cJSON_CreateBool(cJSON_bool boolean) { return new_item(boolean ? cJSON_True : cJSON_False); }

cJSON* cJSON_CreateNumber(double num) {
    cJSON* item = new_item(cJSON_Number);
    if (item) {
        item->valuedouble = num;
        if (num >= 2147483647.0) {
            item->valueint = 2147483647;
        } else if (num <= -2147483648.0) {
            item->valueint = -2147483648;
        } else {
            item->valueint = static_cast<int>(num);
        }
    }
    return item;
}

cJSON* cJSON_CreateString(const char* string) {
    cJSON* item = new_item(cJSON_String);
    if (item) {
        item->valuestring = dup_cstr(string ? string : "");
    }
    return item;
}

cJSON* cJSON_Duplicate(const cJSON* item, cJSON_bool recurse) {
    if (!item) return nullptr;
    cJSON* dup = new_item(item->type);
    if (!dup) return nullptr;
    dup->valueint = item->valueint;
    dup->valuedouble = item->valuedouble;
    if (item->valuestring) dup->valuestring = dup_cstr(item->valuestring);
    if (item->string) dup->string = dup_cstr(item->string);
    if (recurse && item->child) {
        for (const cJSON* c = item->child; c != nullptr; c = c->next) {
            cJSON* child_dup = cJSON_Duplicate(c, 1);
            if (!child_dup) {
                cJSON_Delete(dup);
                return nullptr;
            }
            append_child(dup, child_dup);
        }
    }
    return dup;
}

cJSON_bool cJSON_AddItemToArray(cJSON* array, cJSON* item) {
    if (!array || !item || array == item) return 0;
    append_child(array, item);
    return 1;
}

cJSON_bool cJSON_AddItemToObject(cJSON* object, const char* string, cJSON* item) {
    if (!object || !string || !item || object == item) return 0;
    std::free(item->string);
    item->string = dup_cstr(string);
    append_child(object, item);
    return 1;
}

cJSON* cJSON_AddNullToObject(cJSON* object, const char* name) {
    cJSON* n = cJSON_CreateNull();
    if (cJSON_AddItemToObject(object, name, n)) return n;
    cJSON_Delete(n);
    return nullptr;
}

cJSON* cJSON_AddBoolToObject(cJSON* object, const char* name, cJSON_bool boolean) {
    cJSON* b = cJSON_CreateBool(boolean);
    if (cJSON_AddItemToObject(object, name, b)) return b;
    cJSON_Delete(b);
    return nullptr;
}

cJSON* cJSON_AddNumberToObject(cJSON* object, const char* name, double number) {
    cJSON* n = cJSON_CreateNumber(number);
    if (cJSON_AddItemToObject(object, name, n)) return n;
    cJSON_Delete(n);
    return nullptr;
}

cJSON* cJSON_AddStringToObject(cJSON* object, const char* name, const char* string) {
    cJSON* s = cJSON_CreateString(string);
    if (cJSON_AddItemToObject(object, name, s)) return s;
    cJSON_Delete(s);
    return nullptr;
}

cJSON* cJSON_AddObjectToObject(cJSON* object, const char* name) {
    cJSON* o = cJSON_CreateObject();
    if (cJSON_AddItemToObject(object, name, o)) return o;
    cJSON_Delete(o);
    return nullptr;
}

cJSON* cJSON_AddArrayToObject(cJSON* object, const char* name) {
    cJSON* a = cJSON_CreateArray();
    if (cJSON_AddItemToObject(object, name, a)) return a;
    cJSON_Delete(a);
    return nullptr;
}

cJSON* cJSON_GetObjectItemCaseSensitive(const cJSON* object, const char* string) {
    if (!object || !string) return nullptr;
    for (cJSON* c = object->child; c != nullptr; c = c->next) {
        if (c->string && std::strcmp(c->string, string) == 0) {
            return c;
        }
    }
    return nullptr;
}

int cJSON_GetArraySize(const cJSON* array) {
    if (!array) return 0;
    int n = 0;
    for (const cJSON* c = array->child; c != nullptr; c = c->next) {
        ++n;
    }
    return n;
}

cJSON* cJSON_GetArrayItem(const cJSON* array, int index) {
    if (!array || index < 0) return nullptr;
    cJSON* c = array->child;
    while (c && index > 0) {
        c = c->next;
        --index;
    }
    return c;
}

cJSON_bool cJSON_IsInvalid(const cJSON* item) { return item == nullptr || (item->type & 0xFF) == cJSON_Invalid; }
cJSON_bool cJSON_IsFalse(const cJSON* item) { return item != nullptr && (item->type & 0xFF) == cJSON_False; }
cJSON_bool cJSON_IsTrue(const cJSON* item) { return item != nullptr && (item->type & 0xFF) == cJSON_True; }
cJSON_bool cJSON_IsBool(const cJSON* item) { return item != nullptr && ((item->type & (cJSON_True | cJSON_False)) != 0); }
cJSON_bool cJSON_IsNull(const cJSON* item) { return item != nullptr && (item->type & 0xFF) == cJSON_NULL; }
cJSON_bool cJSON_IsNumber(const cJSON* item) { return item != nullptr && (item->type & 0xFF) == cJSON_Number; }
cJSON_bool cJSON_IsString(const cJSON* item) { return item != nullptr && (item->type & 0xFF) == cJSON_String && item->valuestring != nullptr; }
cJSON_bool cJSON_IsArray(const cJSON* item) { return item != nullptr && (item->type & 0xFF) == cJSON_Array; }
cJSON_bool cJSON_IsObject(const cJSON* item) { return item != nullptr && (item->type & 0xFF) == cJSON_Object; }
