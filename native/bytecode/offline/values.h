#pragma once

#include "io.h"

#include <charconv>
#include <cmath>

namespace ruyijs::bytecode::offline {

// A view is valid for the current block only. Keep the encoded bytes for
// results in the graph instead of allocating a variant/string per JS value.
inline Bytes value(Cursor& cur) {
  const auto* start = cur.p;
  switch (Tag(cur.get<uint8_t>())) {
    case Tag::Undefined:
    case Tag::Null:
    case Tag::False:
    case Tag::True:
    case Tag::Symbol:
    case Tag::BigInt:
      break;
    case Tag::Int32:
    case Tag::Magic:
      cur.take(4);
      break;
    case Tag::Double:
      cur.take(8);
      break;
    case Tag::String: {
      auto length = cur.get<uint32_t>();
      auto count = cur.get<uint8_t>();
      require(count <= kPreview && count <= length, "bad string summary");
      cur.take(2 * count);
      break;
    }
    case Tag::ObjectId:
      require(cur.get<uint64_t>(), "invalid object identity");
      [[fallthrough]];
    case Tag::Object: {
      auto n = cur.get<uint8_t>();
      require(n <= kPreview, "invalid class name");
      cur.take(n);
      break;
    }
    default: throw Error("unknown value tag");
  }
  return {start, size_t(cur.p - start)};
}

inline Bytes values(Cursor& cur, unsigned count) {
  auto* start = cur.p;
  for (unsigned i = 0; i < count; ++i) value(cur);
  return {start, size_t(cur.p - start)};
}

inline bool tagged(Bytes v, Tag tag) {
  return !v.empty() && v[0] == uint8_t(tag);
}
inline uint64_t identity(Bytes v) {
  return tagged(v, Tag::ObjectId) ? load<uint64_t>(v.data() + 1) : 0;
}
inline bool completeString(Bytes v) {
  return tagged(v, Tag::String) && load<uint32_t>(v.data() + 1) == v[5];
}
inline string_view className(Bytes v) {
  if (!tagged(v, Tag::ObjectId) && !tagged(v, Tag::Object)) return {};
  auto p = v.data() + (tagged(v, Tag::ObjectId) ? 9 : 1);
  return {reinterpret_cast<const char*>(p + 1), *p};
}
inline bool named(Bytes v, string_view label) {
  if (!completeString(v) || v[5] != label.size()) return false;
  for (size_t i = 0; i < label.size(); ++i)
    if (load<uint16_t>(v.data() + 6 + 2 * i) != uint8_t(label[i])) return false;
  return true;
}
inline bool number(Bytes v, double& d) {
  if (tagged(v, Tag::Int32)) d = load<int32_t>(v.data() + 1);
  else if (tagged(v, Tag::Double)) d = load<double>(v.data() + 1);
  else return false;
  return std::isfinite(d);
}

inline string hex(Bytes b) {
  static constexpr char digits[] = "0123456789abcdef";
  string out(2 * b.size(), '0');
  for (size_t i = 0; i < b.size(); ++i) {
    out[2 * i] = digits[b[i] >> 4];
    out[2 * i + 1] = digits[b[i] & 15];
  }
  return out;
}

// JSON is only constructed for requested rows. Escape UTF-16 by code unit
// so lone surrogates survive round trips through Python's JSON decoder.
class Json {
  void unit(uint16_t c) {
    if (c >= 32 && c < 127) {
      if (c == '"' || c == '\\') data += '\\';
      data += char(c);
    } else {
      static constexpr char digits[] = "0123456789abcdef";
      data += "\\u";
      for (int i = 12; i >= 0; i -= 4) data += digits[(c >> i) & 15];
    }
  }

 public:
  string data;
  Json& raw(string_view s) { data += s; return *this; }
  Json& comma(bool after) {
    if (after) data += ',';
    return *this;
  }

  Json& str(string_view s) {
    data += '"';
    // URLs and class labels can be truncated in the middle of UTF-8.
    for (size_t i = 0; i < s.size();) {
      uint8_t first = s[i++];
      if (first < 128) {
        unit(first);
        continue;
      }
      if (first < 0xc2 || first > 0xf4) {
        unit(0xfffd);
        continue;
      }
      int n = first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
      uint32_t cp = first & (63 >> n);
      uint8_t lo = first == 0xe0 ? 0xa0 : first == 0xf0 ? 0x90 : 0x80;
      uint8_t hi = first == 0xed ? 0x9f : first == 0xf4 ? 0x8f : 0xbf;
      while (n && i < s.size() && uint8_t(s[i]) >= lo && uint8_t(s[i]) <= hi) {
        cp = (cp << 6) | (s[i++] & 63);
        lo = 0x80;
        hi = 0xbf;
        --n;
      }
      if (n) unit(0xfffd);
      else if (cp <= 0xffff) unit(uint16_t(cp));
      else {
        unit(uint16_t(0xd800 + ((cp - 0x10000) >> 10)));
        unit(uint16_t(0xdc00 + (cp & 1023)));
      }
    }
    data += '"';
    return *this;
  }

  Json& num(bool x) { return raw(x ? "true" : "false"); }
  template <typename T>
  Json& num(T x) {
    char buf[48];
    auto r = std::to_chars(buf, buf + sizeof(buf), x);
    require(r.ec == std::errc(), "number conversion failed");
    data.append(buf, r.ptr);
    if constexpr (std::is_floating_point_v<T>) {
      if (std::find_if(buf, r.ptr, [](char c) { return c == '.' || c == 'e'; }) == r.ptr)
        data += ".0";
    }
    return *this;
  }

  // Bytecode immediates include 16-byte jump tables. Python previously
  // exposed them as arbitrary-precision unsigned integers.
  Json& immediate(Bytes b) {
    string digits = "0";
    for (auto i = b.rbegin(); i != b.rend(); ++i) {
      unsigned carry = *i;
      for (char& c : digits) {
        carry += 256 * (c - '0');
        c = char('0' + carry % 10);
        carry /= 10;
      }
      for (; carry; carry /= 10) digits += char('0' + carry % 10);
    }
    data.append(digits.rbegin(), digits.rend());
    return *this;
  }

  Json& js(Bytes v) {
    if (v.empty()) return raw("null");
    Cursor c(v);
    switch (Tag(c.get<uint8_t>())) {
      case Tag::Undefined: return raw("{\"type\":\"undefined\"}");
      case Tag::Null: return raw("null");
      case Tag::False: return raw("false");
      case Tag::True: return raw("true");
      case Tag::Int32: return num(c.get<int32_t>());
      case Tag::Double: {
        auto d = c.get<double>();
        if (std::isfinite(d)) return num(d);
        return raw("{\"type\":\"double\",\"value\":")
            .str(std::isnan(d) ? "nan" : d < 0 ? "-inf" : "inf").raw("}");
      }
      case Tag::String: {
        auto length = c.get<uint32_t>();
        auto count = c.get<uint8_t>();
        if (length != count)
          raw("{\"type\":\"string\",\"length\":").num(length).raw(",\"prefix\":");
        data += '"';
        for (unsigned i = 0; i < count; ++i) unit(c.get<uint16_t>());
        return raw(length == count ? "\"" : "\"}");
      }
      case Tag::Object:
      case Tag::ObjectId: {
        raw("{\"type\":\"object\"");
        if (tagged(v, Tag::ObjectId)) raw(",\"id\":").num(c.get<uint64_t>());
        auto n = c.get<uint8_t>();
        return raw(",\"class\":").str(c.text(n)).raw("}");
      }
      case Tag::Symbol: return raw("{\"type\":\"symbol\"}");
      case Tag::BigInt: return raw("{\"type\":\"bigint\"}");
      case Tag::Magic: return raw("{\"type\":\"magic\",\"reason\":").num(c.get<uint32_t>()).raw("}");
    }
    throw Error("unknown value tag");
  }

  Json& list(Bytes v) {
    raw("[");
    if (!v.empty()) {
      Cursor c(v);
      while (c.left()) {
        comma(c.p != v.data());
        js(value(c));
      }
    }
    return raw("]");
  }
};

}  // namespace ruyijs::bytecode::offline
