#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace fpga::core {

// Strict RFC-8259 compliant lightweight JSON value & parser shared by C++ paths
// (including Rust-OFF builds for report_diff, ruleset_io, and yosys_backend).
// Supports UTF-8 validation, \uXXXX + UTF-16 surrogate pairs, strict escape
// rejection, nesting depth limits, and trailing-garbage rejection.
struct JsonValue {
    using Array = std::vector<JsonValue>;
    using Object = std::map<std::string, JsonValue, std::less<>>;

    std::variant<std::nullptr_t, bool, std::int64_t, double, std::string, Array, Object> data;

    JsonValue() noexcept : data(nullptr) {}
    JsonValue(std::nullptr_t) noexcept : data(nullptr) {}
    JsonValue(bool v) noexcept : data(v) {}
    JsonValue(std::int64_t v) noexcept : data(v) {}
    JsonValue(double v) noexcept : data(v) {}
    JsonValue(std::string v) noexcept : data(std::move(v)) {}
    JsonValue(Array v) noexcept : data(std::move(v)) {}
    JsonValue(Object v) noexcept : data(std::move(v)) {}

    [[nodiscard]] bool isNull() const noexcept { return std::holds_alternative<std::nullptr_t>(data); }
    [[nodiscard]] bool isBool() const noexcept { return std::holds_alternative<bool>(data); }
    [[nodiscard]] bool isInt() const noexcept { return std::holds_alternative<std::int64_t>(data); }
    [[nodiscard]] bool isDouble() const noexcept { return std::holds_alternative<double>(data); }
    [[nodiscard]] bool isString() const noexcept { return std::holds_alternative<std::string>(data); }
    [[nodiscard]] bool isArray() const noexcept { return std::holds_alternative<Array>(data); }
    [[nodiscard]] bool isObject() const noexcept { return std::holds_alternative<Object>(data); }

    [[nodiscard]] const bool* asBool() const noexcept { return std::get_if<bool>(&data); }
    [[nodiscard]] const std::string* asString() const noexcept { return std::get_if<std::string>(&data); }
    [[nodiscard]] const Array* asArray() const noexcept { return std::get_if<Array>(&data); }
    [[nodiscard]] const Object* asObject() const noexcept { return std::get_if<Object>(&data); }

    [[nodiscard]] std::optional<std::int64_t> asInt() const noexcept {
        if (const auto* i = std::get_if<std::int64_t>(&data)) return *i;
        if (const auto* d = std::get_if<double>(&data)) return static_cast<std::int64_t>(*d);
        return std::nullopt;
    }

    [[nodiscard]] const JsonValue* field(std::string_view key) const noexcept {
        const auto* obj = asObject();
        if (!obj) return nullptr;
        const auto it = obj->find(key);
        return it == obj->end() ? nullptr : &it->second;
    }
};

struct JsonParseResult {
    std::optional<JsonValue> value;
    std::string error;
    std::size_t errorOffset{0};

    [[nodiscard]] bool ok() const noexcept { return value.has_value(); }
};

[[nodiscard]] bool isValidUtf8(std::string_view text) noexcept;
[[nodiscard]] JsonParseResult parseJson(std::string_view input, std::size_t maxDepth = 256);

} // namespace fpga::core
