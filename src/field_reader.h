#pragma once

#include <algorithm>
#include <charconv>
#include <concepts>
#include <cstddef>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>

namespace charmvz {

// Reads the whitespace-separated fields of one log record. It accepts and
// rejects exactly what formatted extraction from a std::istringstream does for
// the field types a record holds, without the stream's per-line construction
// and locale machinery, which dominated the parser's CPU time. Where
// std::from_chars is laxer or stricter than the stream, the stream's rule is
// kept, so a record is malformed under one exactly when it is under the other.
class FieldReader {
public:
  explicit FieldReader(std::string_view record)
      : cur_(record.data()), end_(record.data() + record.size()) {}

  explicit operator bool() const { return !failed_; }

  template <std::integral T> auto operator>>(T &value) -> FieldReader & {
    static_assert(sizeof(T) > 1, "character types are not numeric fields");
    if (failed_)
      return *this;
    skip_spaces();
    // from_chars takes no '+', and no '-' for an unsigned type; the stream
    // takes both and negates an unsigned value modulo 2^N.
    bool negate = false;
    if (cur_ != end_ &&
        (*cur_ == '+' || (*cur_ == '-' && std::is_unsigned_v<T>))) {
      negate = *cur_ == '-';
      ++cur_;
      if (cur_ == end_ || !is_digit(*cur_))
        return fail(value);
    }
    T parsed{};
    const auto [next, error] = std::from_chars(cur_, end_, parsed);
    if (error != std::errc{})
      return fail(value);
    cur_ = next;
    value = negate ? static_cast<T>(T{0} - parsed) : parsed;
    return *this;
  }

  auto operator>>(double &value) -> FieldReader & {
    if (failed_)
      return *this;
    skip_spaces();
    const char *number = cur_;
    if (number != end_ && *number == '+')
      ++number;
    // from_chars also reads "inf" and "nan", which the stream rejects.
    const char *mantissa =
        number == cur_ && number != end_ && *number == '-' ? number + 1
                                                           : number;
    if (mantissa == end_ || !(is_digit(*mantissa) || *mantissa == '.'))
      return fail(value);
    double parsed = 0;
    const auto [next, error] = std::from_chars(number, end_, parsed);
    if (error != std::errc{})
      return fail(value);
    cur_ = next;
    value = parsed;
    return *this;
  }

  // Reads a std::string as the Projections text pup-er writes it: a decimal
  // length, then exactly that many characters with no separator between them.
  // `toProjectionsFile::bytes` emits Tchar as "%c"
  // (charm/src/ck-perf/trace-projections.C:1527), so the characters begin
  // immediately after the length's digits and must be read *without* skipping
  // whitespace -- a note may legitimately start with a space.
  auto pup_string() -> std::string {
    std::size_t length = 0;
    *this >> length;
    if (failed_)
      return {};
    const auto available = static_cast<std::size_t>(end_ - cur_);
    if (length > available)
      failed_ = true;
    std::string value(cur_, std::min(length, available));
    cur_ += value.size();
    return value;
  }

private:
  static auto is_digit(char c) -> bool { return c >= '0' && c <= '9'; }

  void skip_spaces() {
    while (cur_ != end_ && (*cur_ == ' ' || (*cur_ >= '\t' && *cur_ <= '\r')))
      ++cur_;
  }

  template <class T> auto fail(T &value) -> FieldReader & {
    value = 0;
    failed_ = true;
    return *this;
  }

  const char *cur_;
  const char *end_;
  bool failed_ = false;
};

} // namespace charmvz
