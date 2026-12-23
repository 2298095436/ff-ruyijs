#pragma once

#include "trace.h"

namespace ruyijs::bytecode::offline {

inline bool sameNumber(double x, double y) {
  return x == y && (x != 0 || std::signbit(x) == std::signbit(y));
}

inline bool primitive(Bytes v) {
  double unused;
  return number(v, unused) || completeString(v) || tagged(v, Tag::Null) ||
         tagged(v, Tag::True) || tagged(v, Tag::False);
}

inline uint32_t toUint32(double n) {
  // Conversion straight to a C++ integer is undefined for large doubles.
  return uint32_t(int64_t(std::fmod(std::trunc(n), 4294967296.0)));
}

// Constant candidates are checked against the observed JS result. In
// particular, never conflate booleans, signed zeroes or truncated strings.
inline bool fold(string_view op, Bytes a, Bytes b, Bytes observed) {
  double x = 0, y = 0, result = 0, expected = 0;
  if (b.empty() && oneOf(op, {"GetLocal", "SetLocal", "InitLexical", "GetArg", "GetFrameArg",
                             "SetArg", "CheckLexical", "SetRval", "RetRval", "Return",
                             "ToNumeric", "Pos"})) {
    if (number(a, x)) return number(observed, expected) && sameNumber(x, expected);
    return std::equal(a.begin(), a.end(), observed.begin(), observed.end());
  }
  if (op == "Add" && completeString(a) && completeString(b) && completeString(observed)) {
    return a[5] + b[5] == observed[5] &&
           !std::memcmp(a.data() + 6, observed.data() + 6, 2 * a[5]) &&
           !std::memcmp(b.data() + 6, observed.data() + 6 + 2 * a[5], 2 * b[5]);
  }
  if (!number(a, x)) return false;
  if (b.empty()) {
    if (op == "Neg") result = -x;
    else if (op == "Inc") result = x + 1;
    else if (op == "Dec") result = x - 1;
    else if (op == "BitNot") result = int32_t(~toUint32(x));
    else return false;
  } else {
    if (!number(b, y)) return false;
    if (op == "Add") result = x + y;
    else if (op == "Sub") result = x - y;
    else if (op == "Mul") result = x * y;
    else if (op == "Div" && y != 0) result = x / y;
    else if (op == "Mod" && y != 0) result = std::fmod(x, y);
    else if (op == "BitAnd") result = int32_t(toUint32(x) & toUint32(y));
    else if (op == "BitOr") result = int32_t(toUint32(x) | toUint32(y));
    else if (op == "BitXor") result = int32_t(toUint32(x) ^ toUint32(y));
    else if (op == "Lsh") result = int32_t(toUint32(x) << (toUint32(y) & 31));
    else if (op == "Rsh") result = int32_t(toUint32(x)) >> (toUint32(y) & 31);
    else if (op == "Ursh") result = toUint32(x) >> (toUint32(y) & 31);
    else {
      bool test;
      if (op == "Lt") test = x < y;
      else if (op == "Le") test = x <= y;
      else if (op == "Gt") test = x > y;
      else if (op == "Ge") test = x >= y;
      else if (op == "Eq" || op == "StrictEq") test = x == y;
      else if (op == "Ne" || op == "StrictNe") test = x != y;
      else return false;
      return tagged(observed, test ? Tag::True : Tag::False);
    }
  }
  return number(observed, expected) && sameNumber(result, expected);
}

}  // namespace ruyijs::bytecode::offline
