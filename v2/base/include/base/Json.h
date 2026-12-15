#pragma once

// 最小の JSON 値型 + パーサ + シリアライザ（手書き・外部依存なし。大前提 B）。
// 用途は MCP（JSON-RPC over stdio）と、将来の構造化ツール出力。engine の CommandInterpreter が
// 既に手書き JSON を出しているのと同じ方針で、ここに小さな共通ユーティリティとして集約する。
//
// 設計メモ:
//  - Value はコピー可能な値型（入れ子は vector で保持）。順序を保つため object はペアの配列で持つ。
//  - parse は JSON-RPC リクエスト程度（object/array/string/number/bool/null, \uXXXX, サロゲート対）を扱う。
//  - dump はコンパクト出力（空白なし）。整数は小数点なしで出す。
#include <string>
#include <utility>
#include <vector>

namespace ta2 {
namespace json {

class Value {
public:
  enum Type { Null, Bool, Number, String, Array, Object };

  Value() : type_(Null) {}

  static Value null() { return Value(); }
  static Value boolean(bool b) { Value v; v.type_ = Bool; v.bool_ = b; return v; }
  static Value number(double n) { Value v; v.type_ = Number; v.num_ = n; v.isInt_ = false; return v; }
  static Value integer(long long n) { Value v; v.type_ = Number; v.num_ = (double)n; v.isInt_ = true; return v; }
  static Value string(std::string s) { Value v; v.type_ = String; v.str_ = std::move(s); return v; }
  static Value array() { Value v; v.type_ = Array; return v; }
  static Value object() { Value v; v.type_ = Object; return v; }

  Type type() const { return type_; }
  bool isNull() const { return type_ == Null; }
  bool isBool() const { return type_ == Bool; }
  bool isNumber() const { return type_ == Number; }
  bool isString() const { return type_ == String; }
  bool isArray() const { return type_ == Array; }
  bool isObject() const { return type_ == Object; }

  bool asBool() const { return type_ == Bool ? bool_ : false; }
  double asNumber() const { return type_ == Number ? num_ : 0.0; }
  long long asInt() const { return type_ == Number ? (long long)num_ : 0; }
  const std::string& asString() const { return str_; } // String 以外は空文字

  // ---- object ----
  const Value* get(const std::string& key) const;       // 無ければ nullptr
  bool has(const std::string& key) const { return get(key) != nullptr; }
  void set(const std::string& key, Value v);             // 既存キーは置換、無ければ追加（順序保持）
  std::string getStr(const std::string& key, const std::string& def = "") const;
  const std::vector<std::pair<std::string, Value>>& members() const { return obj_; }

  // ---- array ----
  void push(Value v) { arr_.push_back(std::move(v)); }
  const std::vector<Value>& items() const { return arr_; }

  std::string dump() const; // コンパクト（空白なし）

private:
  void dumpTo(std::string& out) const;

  Type type_;
  bool bool_ = false;
  bool isInt_ = false; // Number のとき: 整数として出力するか
  double num_ = 0.0;
  std::string str_;
  std::vector<Value> arr_;
  std::vector<std::pair<std::string, Value>> obj_;
};

// JSON テキストを解釈する。成功で err は空、失敗で Null を返し err に理由を入れる。
Value parse(const std::string& text, std::string& err);

} // namespace json
} // namespace ta2
