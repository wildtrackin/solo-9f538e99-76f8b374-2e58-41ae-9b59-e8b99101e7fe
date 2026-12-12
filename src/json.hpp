// Minimal JSON value/parser/writer used by the rig HTTP service.
// Supports the subset of JSON needed by the API: objects, arrays, strings,
// numbers, booleans and null.  Parsing is strict (no trailing garbage, no
// comments, no NaN/Infinity).
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace json {

class ParseError : public std::runtime_error {
public:
  explicit ParseError(const std::string& what) : std::runtime_error(what) {}
};

class Value {
public:
  enum class Type { Null, Bool, Number, String, Array, Object };

  Value() : type_(Type::Null) {}
  static Value boolean(bool b) {
    Value v;
    v.type_ = Type::Bool;
    v.bool_ = b;
    return v;
  }
  static Value number(double d) {
    Value v;
    v.type_ = Type::Number;
    v.num_ = d;
    return v;
  }
  static Value string(std::string s) {
    Value v;
    v.type_ = Type::String;
    v.str_ = std::move(s);
    return v;
  }
  static Value array() {
    Value v;
    v.type_ = Type::Array;
    return v;
  }
  static Value object() {
    Value v;
    v.type_ = Type::Object;
    return v;
  }

  Type type() const { return type_; }
  bool is_null() const { return type_ == Type::Null; }
  bool is_bool() const { return type_ == Type::Bool; }
  bool is_number() const { return type_ == Type::Number; }
  bool is_string() const { return type_ == Type::String; }
  bool is_array() const { return type_ == Type::Array; }
  bool is_object() const { return type_ == Type::Object; }

  bool as_bool() const {
    if (!is_bool()) throw ParseError("value is not a bool");
    return bool_;
  }
  double as_number() const {
    if (!is_number()) throw ParseError("value is not a number");
    return num_;
  }
  const std::string& as_string() const {
    if (!is_string()) throw ParseError("value is not a string");
    return str_;
  }
  std::vector<Value>& items() {
    if (!is_array()) throw ParseError("value is not an array");
    return arr_;
  }
  const std::vector<Value>& items() const {
    if (!is_array()) throw ParseError("value is not an array");
    return arr_;
  }
  std::vector<std::pair<std::string, Value>>& members() {
    if (!is_object()) throw ParseError("value is not an object");
    return obj_;
  }
  const std::vector<std::pair<std::string, Value>>& members() const {
    if (!is_object()) throw ParseError("value is not an object");
    return obj_;
  }

  const Value* find(const std::string& key) const {
    if (!is_object()) return nullptr;
    for (const auto& kv : obj_)
      if (kv.first == key) return &kv.second;
    return nullptr;
  }

  void set(const std::string& key, Value v) {
    if (!is_object()) throw ParseError("value is not an object");
    for (auto& kv : obj_)
      if (kv.first == key) {
        kv.second = std::move(v);
        return;
      }
    obj_.emplace_back(key, std::move(v));
  }
  void push(Value v) {
    if (!is_array()) throw ParseError("value is not an array");
    arr_.push_back(std::move(v));
  }

  std::string dump() const {
    std::string out;
    dump_to(out);
    return out;
  }

private:
  void dump_to(std::string& out) const {
    switch (type_) {
    case Type::Null:
      out += "null";
      break;
    case Type::Bool:
      out += bool_ ? "true" : "false";
      break;
    case Type::Number: {
      if (!std::isfinite(num_)) {
        out += "null";
        break;
      }
      char buf[64];
      // shortest round-trippable representation, integer-valued stays integral
      if (num_ == std::floor(num_) && std::fabs(num_) < 1e15) {
        std::snprintf(buf, sizeof(buf), "%.17g", num_);
        // %g may render 202 as 202; that is valid JSON.
      } else {
        std::snprintf(buf, sizeof(buf), "%.17g", num_);
      }
      out += buf;
      break;
    }
    case Type::String:
      dump_string(out, str_);
      break;
    case Type::Array: {
      out += '[';
      for (std::size_t i = 0; i < arr_.size(); ++i) {
        if (i) out += ',';
        arr_[i].dump_to(out);
      }
      out += ']';
      break;
    }
    case Type::Object: {
      out += '{';
      for (std::size_t i = 0; i < obj_.size(); ++i) {
        if (i) out += ',';
        dump_string(out, obj_[i].first);
        out += ':';
        obj_[i].second.dump_to(out);
      }
      out += '}';
      break;
    }
    }
  }

  static void dump_string(std::string& out, const std::string& s) {
    out += '"';
    for (unsigned char c : s) {
      switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out += static_cast<char>(c);
        }
      }
    }
    out += '"';
  }

  Type type_ = Type::Null;
  bool bool_ = false;
  double num_ = 0.0;
  std::string str_;
  std::vector<Value> arr_;
  std::vector<std::pair<std::string, Value>> obj_;
};

class Parser {
public:
  explicit Parser(const std::string& text) : s_(text) {}

  Value parse() {
    skip_ws();
    Value v = parse_value();
    skip_ws();
    if (pos_ != s_.size()) fail("trailing characters");
    return v;
  }

private:
  [[noreturn]] void fail(const std::string& msg) const {
    throw ParseError("JSON parse error at offset " + std::to_string(pos_) + ": " + msg);
  }

  void skip_ws() {
    while (pos_ < s_.size()) {
      char c = s_[pos_];
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
        ++pos_;
      else
        break;
    }
  }

  bool consume(char c) {
    if (pos_ < s_.size() && s_[pos_] == c) {
      ++pos_;
      return true;
    }
    return false;
  }

  void expect(char c) {
    if (!consume(c)) fail(std::string("expected '") + c + "'");
  }

  Value parse_value() {
    if (pos_ >= s_.size()) fail("unexpected end of input");
    const char c = s_[pos_];
    if (c == '{') return parse_object();
    if (c == '[') return parse_array();
    if (c == '"') return Value::string(parse_string());
    if (c == 't') { expect_literal("true"); return Value::boolean(true); }
    if (c == 'f') { expect_literal("false"); return Value::boolean(false); }
    if (c == 'n') { expect_literal("null"); return Value(); }
    if (c == '-' || (c >= '0' && c <= '9')) return parse_number();
    fail("unexpected character");
  }

  void expect_literal(const char* lit) {
    for (const char* p = lit; *p; ++p) {
      if (pos_ >= s_.size() || s_[pos_] != *p) fail(std::string("expected ") + lit);
      ++pos_;
    }
  }

  Value parse_object() {
    expect('{');
    Value v = Value::object();
    skip_ws();
    if (consume('}')) return v;
    for (;;) {
      skip_ws();
      if (pos_ >= s_.size() || s_[pos_] != '"') fail("expected object key");
      std::string key = parse_string();
      skip_ws();
      expect(':');
      skip_ws();
      Value item = parse_value();
      if (v.find(key)) fail("duplicate object key");
      v.set(key, std::move(item));
      skip_ws();
      if (consume(',')) continue;
      expect('}');
      return v;
    }
  }

  Value parse_array() {
    expect('[');
    Value v = Value::array();
    skip_ws();
    if (consume(']')) return v;
    for (;;) {
      skip_ws();
      v.push(parse_value());
      skip_ws();
      if (consume(',')) continue;
      expect(']');
      return v;
    }
  }

  std::string parse_string() {
    expect('"');
    std::string out;
    while (pos_ < s_.size()) {
      unsigned char c = static_cast<unsigned char>(s_[pos_++]);
      if (c == '"') return out;
      if (c == '\\') {
        if (pos_ >= s_.size()) fail("truncated escape");
        char e = s_[pos_++];
        switch (e) {
        case '"': out += '"'; break;
        case '\\': out += '\\'; break;
        case '/': out += '/'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'n': out += '\n'; break;
        case 'r': out += '\r'; break;
        case 't': out += '\t'; break;
        case 'u': out += parse_unicode_escape(); break;
        default: fail("invalid escape");
        }
      } else if (c < 0x20) {
        fail("control character in string");
      } else {
        out += static_cast<char>(c);
      }
    }
    fail("unterminated string");
  }

  static void append_utf8(std::string& out, unsigned cp) {
    if (cp <= 0x7F) {
      out += static_cast<char>(cp);
    } else if (cp <= 0x7FF) {
      out += static_cast<char>(0xC0 | (cp >> 6));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp <= 0xFFFF) {
      out += static_cast<char>(0xE0 | (cp >> 12));
      out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
      out += static_cast<char>(0xF0 | (cp >> 18));
      out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
      out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    }
  }

  std::string parse_unicode_escape() {
    if (pos_ + 4 > s_.size()) fail("truncated \\u escape");
    unsigned cp = 0;
    for (int i = 0; i < 4; ++i) {
      char c = s_[pos_++];
      cp <<= 4;
      if (c >= '0' && c <= '9') cp |= unsigned(c - '0');
      else if (c >= 'a' && c <= 'f') cp |= unsigned(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') cp |= unsigned(c - 'A' + 10);
      else fail("invalid hex digit");
    }
    // Surrogate pair handling (BMP only usage here; keep it simple but correct).
    if (cp >= 0xD800 && cp <= 0xDBFF) {
      if (pos_ + 6 <= s_.size() && s_[pos_] == '\\' && s_[pos_ + 1] == 'u') {
        pos_ += 2;
        unsigned lo = 0;
        for (int i = 0; i < 4; ++i) {
          char c = s_[pos_++];
          lo <<= 4;
          if (c >= '0' && c <= '9') lo |= unsigned(c - '0');
          else if (c >= 'a' && c <= 'f') lo |= unsigned(c - 'a' + 10);
          else if (c >= 'A' && c <= 'F') lo |= unsigned(c - 'A' + 10);
          else fail("invalid hex digit");
        }
        if (lo >= 0xDC00 && lo <= 0xDFFF)
          cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
        else
          fail("invalid low surrogate");
      } else {
        fail("missing low surrogate");
      }
    }
    std::string out;
    append_utf8(out, cp);
    return out;
  }

  Value parse_number() {
    const std::size_t start = pos_;
    if (consume('-')) {
      if (pos_ >= s_.size()) fail("truncated number");
    }
    if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9')
      fail("invalid number");
    if (s_[pos_] == '0') {
      ++pos_;
    } else {
      while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
    }
    if (pos_ < s_.size() && s_[pos_] == '.') {
      ++pos_;
      if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9')
        fail("invalid fraction");
      while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
    }
    if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
      ++pos_;
      if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
      if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9')
        fail("invalid exponent");
      while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
    }
    const std::string tok = s_.substr(start, pos_ - start);
    char* end = nullptr;
    const double d = std::strtod(tok.c_str(), &end);
    if (end != tok.c_str() + tok.size() || !std::isfinite(d))
      fail("invalid number value");
    return Value::number(d);
  }

  const std::string& s_;
  std::size_t pos_ = 0;
};

inline Value parse(const std::string& text) { return Parser(text).parse(); }

// Helpers used by the service.
inline bool is_integral(double v) {
  return std::isfinite(v) && v == std::floor(v) && std::fabs(v) < 1e15;
}

} // namespace json
