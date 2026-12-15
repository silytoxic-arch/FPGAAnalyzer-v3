#include "core/mini_json.h"

#include <charconv>
#include <cmath>
#include <limits>

namespace fpga::core {

bool isValidUtf8(std::string_view text) noexcept {
    const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
    const std::size_t len = text.size();
    std::size_t i = 0;
    while (i < len) {
        const unsigned char b0 = bytes[i];
        if (b0 <= 0x7F) {
            ++i;
        } else if (b0 >= 0xC2 && b0 <= 0xDF) {
            if (i + 1 >= len) return false;
            const unsigned char b1 = bytes[i + 1];
            if ((b1 & 0xC0) != 0x80) return false;
            i += 2;
        } else if (b0 >= 0xE0 && b0 <= 0xEF) {
            if (i + 2 >= len) return false;
            const unsigned char b1 = bytes[i + 1];
            const unsigned char b2 = bytes[i + 2];
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) return false;
            if (b0 == 0xE0 && b1 < 0xA0) return false; // overlong
            if (b0 == 0xED && b1 >= 0xA0) return false; // UTF-16 surrogate U+D800..U+DFFF
            i += 3;
        } else if (b0 >= 0xF0 && b0 <= 0xF4) {
            if (i + 3 >= len) return false;
            const unsigned char b1 = bytes[i + 1];
            const unsigned char b2 = bytes[i + 2];
            const unsigned char b3 = bytes[i + 3];
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) return false;
            if (b0 == 0xF0 && b1 < 0x90) return false; // overlong
            if (b0 == 0xF4 && b1 > 0x8F) return false; // > U+10FFFF
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

namespace {

void appendUtf8Codepoint(std::string& out, std::uint32_t cp) {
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

class StrictJsonParser {
public:
    StrictJsonParser(std::string_view input, std::size_t maxDepth)
        : in_(input), maxDepth_(maxDepth) {}

    JsonParseResult parse() {
        if (!isValidUtf8(in_)) {
            return fail("输入不是合法 UTF-8 编码");
        }
        // Strip optional UTF-8 BOM
        if (in_.size() >= 3 &&
            static_cast<unsigned char>(in_[0]) == 0xEF &&
            static_cast<unsigned char>(in_[1]) == 0xBB &&
            static_cast<unsigned char>(in_[2]) == 0xBF) {
            pos_ = 3;
        }
        skipWs();
        auto val = parseValue(0);
        if (!val) {
            return JsonParseResult{std::nullopt, error_, errorOffset_};
        }
        skipWs();
        if (pos_ != in_.size()) {
            return fail("JSON 尾部存在多余字符");
        }
        return JsonParseResult{std::move(val), {}, 0};
    }

private:
    JsonParseResult fail(std::string msg) {
        if (error_.empty()) {
            error_ = std::move(msg);
            errorOffset_ = pos_;
        }
        return JsonParseResult{std::nullopt, error_, errorOffset_};
    }

    std::nullopt_t setErr(std::string msg) {
        if (error_.empty()) {
            error_ = std::move(msg);
            errorOffset_ = pos_;
        }
        return std::nullopt;
    }

    void skipWs() noexcept {
        while (pos_ < in_.size()) {
            const char c = in_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    bool consume(char c) noexcept {
        skipWs();
        if (pos_ < in_.size() && in_[pos_] == c) {
            ++pos_;
            return true;
        }
        return false;
    }

    std::optional<std::uint16_t> parseHex4() {
        if (pos_ + 4 > in_.size()) return setErr("不完整的 \\uXXXX 转义序列");
        std::uint16_t val = 0;
        for (int i = 0; i < 4; ++i) {
            const char ch = in_[pos_++];
            std::uint16_t nib = 0;
            if (ch >= '0' && ch <= '9') nib = static_cast<std::uint16_t>(ch - '0');
            else if (ch >= 'a' && ch <= 'f') nib = static_cast<std::uint16_t>(ch - 'a' + 10);
            else if (ch >= 'A' && ch <= 'F') nib = static_cast<std::uint16_t>(ch - 'A' + 10);
            else return setErr("非法的十六进制 Unicode 转义字符");
            val = static_cast<std::uint16_t>((val << 4) | nib);
        }
        return val;
    }

    std::optional<std::string> parseString() {
        skipWs();
        if (pos_ >= in_.size() || in_[pos_] != '"') return setErr("期望字符串起始双引号");
        ++pos_;
        std::string out;
        while (pos_ < in_.size()) {
            const unsigned char uc = static_cast<unsigned char>(in_[pos_]);
            if (uc < 0x20u) {
                return setErr("JSON 字符串包含未转义的控制字符");
            }
            const char c = in_[pos_++];
            if (c == '"') return out;
            if (c == '\\') {
                if (pos_ >= in_.size()) return setErr("字符串转义符位于输入末尾");
                const char esc = in_[pos_++];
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
                    const auto u1 = parseHex4();
                    if (!u1) return std::nullopt;
                    const std::uint16_t code1 = *u1;
                    if (code1 >= 0xD800u && code1 <= 0xDBFFu) {
                        // High surrogate must be followed by \uDC00..\uDFFF
                        if (pos_ + 2 > in_.size() || in_[pos_] != '\\' || in_[pos_ + 1] != 'u') {
                            return setErr("孤立的 UTF-16 高代理项");
                        }
                        pos_ += 2;
                        const auto u2 = parseHex4();
                        if (!u2) return std::nullopt;
                        const std::uint16_t code2 = *u2;
                        if (code2 < 0xDC00u || code2 > 0xDFFFu) {
                            return setErr("非法的 UTF-16 低代理项");
                        }
                        const std::uint32_t cp =
                            0x10000u + ((static_cast<std::uint32_t>(code1 - 0xD800u) << 10) |
                                        static_cast<std::uint32_t>(code2 - 0xDC00u));
                        appendUtf8Codepoint(out, cp);
                    } else if (code1 >= 0xDC00u && code1 <= 0xDFFFu) {
                        return setErr("孤立的 UTF-16 低代理项");
                    } else {
                        appendUtf8Codepoint(out, code1);
                    }
                    break;
                }
                default:
                    return setErr("非法的 JSON 字符串转义字符");
                }
            } else {
                out.push_back(c);
            }
        }
        return setErr("未闭合的 JSON 字符串");
    }

    std::optional<JsonValue> parseNumber() {
        skipWs();
        const std::size_t start = pos_;
        if (pos_ < in_.size() && in_[pos_] == '-') ++pos_;
        if (pos_ >= in_.size()) return setErr("非法的 JSON 数字");
        if (in_[pos_] == '0') {
            ++pos_;
            if (pos_ < in_.size() && in_[pos_] >= '0' && in_[pos_] <= '9') {
                return setErr("JSON 数字不允许前导零");
            }
        } else if (in_[pos_] >= '1' && in_[pos_] <= '9') {
            while (pos_ < in_.size() && in_[pos_] >= '0' && in_[pos_] <= '9') ++pos_;
        } else {
            return setErr("非法的 JSON 数字");
        }
        bool isFloat = false;
        if (pos_ < in_.size() && in_[pos_] == '.') {
            isFloat = true;
            ++pos_;
            if (pos_ >= in_.size() || in_[pos_] < '0' || in_[pos_] > '9') {
                return setErr("小数点后缺少数字");
            }
            while (pos_ < in_.size() && in_[pos_] >= '0' && in_[pos_] <= '9') ++pos_;
        }
        if (pos_ < in_.size() && (in_[pos_] == 'e' || in_[pos_] == 'E')) {
            isFloat = true;
            ++pos_;
            if (pos_ < in_.size() && (in_[pos_] == '+' || in_[pos_] == '-')) ++pos_;
            if (pos_ >= in_.size() || in_[pos_] < '0' || in_[pos_] > '9') {
                return setErr("指数部分缺少数字");
            }
            while (pos_ < in_.size() && in_[pos_] >= '0' && in_[pos_] <= '9') ++pos_;
        }
        const auto slice = in_.substr(start, pos_ - start);
        if (!isFloat) {
            std::int64_t val = 0;
            const auto [ptr, ec] = std::from_chars(slice.data(), slice.data() + slice.size(), val);
            if (ec == std::errc{} && ptr == slice.data() + slice.size()) {
                return JsonValue{val};
            }
        }
        try {
            const double d = std::stod(std::string(slice));
            if (!std::isfinite(d)) return setErr("数字溢出");
            return JsonValue{d};
        } catch (...) {
            return setErr("数字解析失败");
        }
    }

    std::optional<JsonValue> parseValue(std::size_t depth) {
        if (depth > maxDepth_) {
            return setErr("JSON 嵌套深度超过限制");
        }
        skipWs();
        if (pos_ >= in_.size()) return setErr("意外的输入结束");
        const char c = in_[pos_];
        if (c == '"') {
            auto s = parseString();
            if (!s) return std::nullopt;
            return JsonValue{std::move(*s)};
        }
        if (c == '{') {
            ++pos_;
            JsonValue::Object obj;
            skipWs();
            if (consume('}')) return JsonValue{std::move(obj)};
            for (;;) {
                auto key = parseString();
                if (!key) return std::nullopt;
                if (!consume(':')) return setErr("对象键后缺少冒号");
                auto val = parseValue(depth + 1);
                if (!val) return std::nullopt;
                obj.insert_or_assign(std::move(*key), std::move(*val));
                skipWs();
                if (consume('}')) return JsonValue{std::move(obj)};
                if (!consume(',')) return setErr("对象成员之间缺少逗号");
            }
        }
        if (c == '[') {
            ++pos_;
            JsonValue::Array arr;
            skipWs();
            if (consume(']')) return JsonValue{std::move(arr)};
            for (;;) {
                auto val = parseValue(depth + 1);
                if (!val) return std::nullopt;
                arr.push_back(std::move(*val));
                skipWs();
                if (consume(']')) return JsonValue{std::move(arr)};
                if (!consume(',')) return setErr("数组元素之间缺少逗号");
            }
        }
        if (c == 't' && in_.substr(pos_, 4) == "true") { pos_ += 4; return JsonValue{true}; }
        if (c == 'f' && in_.substr(pos_, 5) == "false") { pos_ += 5; return JsonValue{false}; }
        if (c == 'n' && in_.substr(pos_, 4) == "null") { pos_ += 4; return JsonValue{nullptr}; }
        if (c == '-' || (c >= '0' && c <= '9')) return parseNumber();
        return setErr("非法的 JSON 值起始字符");
    }

    std::string_view in_;
    std::size_t pos_{0};
    std::size_t maxDepth_{256};
    std::string error_;
    std::size_t errorOffset_{0};
};

} // namespace

JsonParseResult parseJson(std::string_view input, std::size_t maxDepth) {
    return StrictJsonParser(input, maxDepth).parse();
}

} // namespace fpga::core
