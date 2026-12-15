#include "base/Json.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ta2 {
namespace json {

// ---- object アクセス ----
const Value* Value::get(const std::string& key) const {
  if (type_ != Object) return nullptr;
  for (const auto& kv : obj_) if (kv.first == key) return &kv.second;
  return nullptr;
}
void Value::set(const std::string& key, Value v) {
  if (type_ != Object) { type_ = Object; obj_.clear(); }
  for (auto& kv : obj_) if (kv.first == key) { kv.second = std::move(v); return; }
  obj_.emplace_back(key, std::move(v));
}
std::string Value::getStr(const std::string& key, const std::string& def) const {
  const Value* v = get(key);
  return (v && v->type_ == String) ? v->str_ : def;
}

// ---- シリアライズ ----
static void escapeTo(std::string& out, const std::string& s) {
  out += '"';
  for (unsigned char c : s) {
    switch (c) {
      case '"':  out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b";  break;
      case '\f': out += "\\f";  break;
      case '\n': out += "\\n";  break;
      case '\r': out += "\\r";  break;
      case '\t': out += "\\t";  break;
      default:
        if (c < 0x20) { char b[8]; snprintf(b, sizeof(b), "\\u%04x", c); out += b; }
        else out += (char)c; // UTF-8 はそのまま通す
    }
  }
  out += '"';
}

void Value::dumpTo(std::string& out) const {
  switch (type_) {
    case Null:   out += "null"; break;
    case Bool:   out += (bool_ ? "true" : "false"); break;
    case Number: {
      if (isInt_ || (std::isfinite(num_) && num_ == std::floor(num_) &&
                     num_ >= -9.0e15 && num_ <= 9.0e15)) {
        char b[32]; snprintf(b, sizeof(b), "%lld", (long long)num_); out += b;
      } else if (!std::isfinite(num_)) {
        out += "null"; // JSON は Inf/NaN を持てない
      } else {
        char b[32]; snprintf(b, sizeof(b), "%.17g", num_); out += b;
      }
      break;
    }
    case String: escapeTo(out, str_); break;
    case Array: {
      out += '[';
      for (size_t i = 0; i < arr_.size(); i++) { if (i) out += ','; arr_[i].dumpTo(out); }
      out += ']';
      break;
    }
    case Object: {
      out += '{';
      for (size_t i = 0; i < obj_.size(); i++) {
        if (i) out += ',';
        escapeTo(out, obj_[i].first);
        out += ':';
        obj_[i].second.dumpTo(out);
      }
      out += '}';
      break;
    }
  }
}

std::string Value::dump() const { std::string out; dumpTo(out); return out; }

// ---- パーサ（再帰下降） ----
namespace {

struct Parser {
  const char* p;
  const char* end;
  std::string err;

  void skipWs() { while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++; }
  bool fail(const char* m) { if (err.empty()) err = m; return false; }

  // UTF-8 1 文字を追記（code point）。
  static void appendUtf8(std::string& out, unsigned cp) {
    if (cp <= 0x7f) out += (char)cp;
    else if (cp <= 0x7ff) { out += (char)(0xc0 | (cp >> 6)); out += (char)(0x80 | (cp & 0x3f)); }
    else if (cp <= 0xffff) { out += (char)(0xe0 | (cp >> 12)); out += (char)(0x80 | ((cp >> 6) & 0x3f)); out += (char)(0x80 | (cp & 0x3f)); }
    else { out += (char)(0xf0 | (cp >> 18)); out += (char)(0x80 | ((cp >> 12) & 0x3f)); out += (char)(0x80 | ((cp >> 6) & 0x3f)); out += (char)(0x80 | (cp & 0x3f)); }
  }

  bool hex4(unsigned& out) {
    if (end - p < 4) return fail("truncated \\u escape");
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
      char c = p[i]; v <<= 4;
      if (c >= '0' && c <= '9') v |= (c - '0');
      else if (c >= 'a' && c <= 'f') v |= (c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') v |= (c - 'A' + 10);
      else return fail("bad hex in \\u escape");
    }
    p += 4; out = v; return true;
  }

  bool parseString(std::string& out) {
    // 先頭の '"' は呼び出し側で消費済み
    while (p < end) {
      char c = *p++;
      if (c == '"') return true;
      if (c == '\\') {
        if (p >= end) return fail("truncated escape");
        char e = *p++;
        switch (e) {
          case '"':  out += '"';  break;
          case '\\': out += '\\'; break;
          case '/':  out += '/';  break;
          case 'b':  out += '\b'; break;
          case 'f':  out += '\f'; break;
          case 'n':  out += '\n'; break;
          case 'r':  out += '\r'; break;
          case 't':  out += '\t'; break;
          case 'u': {
            unsigned cp;
            if (!hex4(cp)) return false;
            if (cp >= 0xd800 && cp <= 0xdbff) { // 上位サロゲート → 下位を要求
              if (end - p >= 2 && p[0] == '\\' && p[1] == 'u') {
                p += 2; unsigned lo;
                if (!hex4(lo)) return false;
                if (lo >= 0xdc00 && lo <= 0xdfff)
                  cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
                else return fail("bad low surrogate");
              } else return fail("missing low surrogate");
            }
            appendUtf8(out, cp);
            break;
          }
          default: return fail("bad escape char");
        }
      } else {
        out += c;
      }
    }
    return fail("unterminated string");
  }

  bool parseValue(Value& out) {
    skipWs();
    if (p >= end) return fail("unexpected end");
    char c = *p;
    if (c == '"') { p++; std::string s; if (!parseString(s)) return false; out = Value::string(std::move(s)); return true; }
    if (c == '{') return parseObject(out);
    if (c == '[') return parseArray(out);
    if (c == 't') { if (end - p >= 4 && strncmp(p, "true", 4) == 0)  { p += 4; out = Value::boolean(true);  return true; } return fail("bad literal"); }
    if (c == 'f') { if (end - p >= 5 && strncmp(p, "false", 5) == 0) { p += 5; out = Value::boolean(false); return true; } return fail("bad literal"); }
    if (c == 'n') { if (end - p >= 4 && strncmp(p, "null", 4) == 0)  { p += 4; out = Value::null();         return true; } return fail("bad literal"); }
    if (c == '-' || (c >= '0' && c <= '9')) return parseNumber(out);
    return fail("unexpected character");
  }

  bool parseNumber(Value& out) {
    const char* s = p;
    bool isInt = true;
    if (p < end && *p == '-') p++;
    while (p < end && *p >= '0' && *p <= '9') p++;
    if (p < end && *p == '.') { isInt = false; p++; while (p < end && *p >= '0' && *p <= '9') p++; }
    if (p < end && (*p == 'e' || *p == 'E')) { isInt = false; p++; if (p < end && (*p == '+' || *p == '-')) p++; while (p < end && *p >= '0' && *p <= '9') p++; }
    std::string tok(s, p - s);
    if (tok.empty() || tok == "-") return fail("bad number");
    double d = strtod(tok.c_str(), nullptr);
    out = isInt ? Value::integer((long long)d) : Value::number(d);
    return true;
  }

  bool parseArray(Value& out) {
    p++; // '['
    out = Value::array();
    skipWs();
    if (p < end && *p == ']') { p++; return true; }
    for (;;) {
      Value v;
      if (!parseValue(v)) return false;
      out.push(std::move(v));
      skipWs();
      if (p >= end) return fail("unterminated array");
      if (*p == ',') { p++; continue; }
      if (*p == ']') { p++; return true; }
      return fail("expected ',' or ']'");
    }
  }

  bool parseObject(Value& out) {
    p++; // '{'
    out = Value::object();
    skipWs();
    if (p < end && *p == '}') { p++; return true; }
    for (;;) {
      skipWs();
      if (p >= end || *p != '"') return fail("expected object key");
      p++; std::string key;
      if (!parseString(key)) return false;
      skipWs();
      if (p >= end || *p != ':') return fail("expected ':'");
      p++;
      Value v;
      if (!parseValue(v)) return false;
      out.set(key, std::move(v));
      skipWs();
      if (p >= end) return fail("unterminated object");
      if (*p == ',') { p++; continue; }
      if (*p == '}') { p++; return true; }
      return fail("expected ',' or '}'");
    }
  }
};

} // namespace

Value parse(const std::string& text, std::string& err) {
  Parser ps{text.data(), text.data() + text.size(), ""};
  Value v;
  if (!ps.parseValue(v)) { err = ps.err.empty() ? "parse error" : ps.err; return Value::null(); }
  ps.skipWs();
  if (ps.p != ps.end) { err = "trailing characters"; return Value::null(); }
  err.clear();
  return v;
}

} // namespace json
} // namespace ta2
