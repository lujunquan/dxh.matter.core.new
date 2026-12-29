/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Generic JSON value for the host-side DUWI cloud API.  It is a small,
 * self-contained RFC 8259 parser/serializer: no third-party JSON dependency,
 * no SDK header, no I/O.
 *
 * Design points:
 *
 *   - An object preserves insertion order (the Go cloud request structs are
 *     emitted in field order) but lookups are by key.  Re-setting an existing
 *     key replaces its value in place.
 *   - A number keeps the exact token text that was parsed, so large integers,
 *     money amounts and other values never round-trip through `double` and
 *     never lose precision.  `AsInt64()` / `AsDouble()` are convenience
 *     conversions on top of that text; they return the caller's fallback when
 *     the value is not a number or cannot be represented.
 *   - `Serialize()` produces compact valid JSON.  Strings use JSON escaping;
 *     unlike Go's encoding/json it does not HTML-escape '<', '>', '&' or
 *     U+2028/U+2029 (those are legal raw JSON characters).
 *   - Parsing is strict: exactly one JSON value, valid UTF-8, valid escapes,
 *     no trailing commas, no leading zeros, bounded nesting depth.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace dxh::duwi {

class JsonValue
{
public:
    enum class Type
    {
        Null,
        Bool,
        Number,
        String,
        Array,
        Object,
    };

    using Array  = std::vector<JsonValue>;
    using Object = std::vector<std::pair<std::string, JsonValue>>;

    JsonValue() noexcept = default;
    JsonValue(std::nullptr_t) noexcept {}

    JsonValue(bool value) noexcept : mType(Type::Bool), mBool(value) {}

    template <typename T, typename std::enable_if<std::is_integral<T>::value && !std::is_same<T, bool>::value, int>::type = 0>
    JsonValue(T value) noexcept : mType(Type::Number), mText(std::to_string(value))
    {}

    /// Finite doubles are stored using the shortest round-trip decimal text.
    /// NaN and +/-Infinity have no JSON representation and become Null.
    JsonValue(double value);

    /// nullptr becomes Null; any other pointer is copied as a String.
    JsonValue(const char * value);

    JsonValue(std::string value) : mType(Type::String), mText(std::move(value)) {}
    JsonValue(std::string_view value) : mType(Type::String), mText(value) {}
    JsonValue(Array value) : mType(Type::Array), mArray(std::move(value)) {}
    JsonValue(Object value) : mType(Type::Object), mObject(std::move(value)) {}

    static JsonValue MakeArray();
    static JsonValue MakeObject();

    /// Parses exactly one JSON value from `text`.  Returns nullopt on error and,
    /// when `error` is non-null, writes a short description with a byte offset
    /// (never the input itself, which may contain credentials).
    static std::optional<JsonValue> Parse(std::string_view text, std::string * error = nullptr);

    /// Compact serialization (no whitespace beyond what the grammar needs).
    std::string Serialize() const;

    /// Human-readable serialization.  indentWidth <= 0 is the same as
    /// Serialize().  The output parses back to an equal value.
    std::string SerializePretty(int indentWidth = 2) const;

    Type GetType() const noexcept { return mType; }
    bool IsNull() const noexcept { return mType == Type::Null; }
    bool IsBool() const noexcept { return mType == Type::Bool; }
    bool IsNumber() const noexcept { return mType == Type::Number; }
    bool IsString() const noexcept { return mType == Type::String; }
    bool IsArray() const noexcept { return mType == Type::Array; }
    bool IsObject() const noexcept { return mType == Type::Object; }

    /// Type-checking conversions; each returns `fallback` when the value has a
    /// different type (or the numeric text is not representable).
    bool AsBool(bool fallback = false) const noexcept;
    std::int64_t AsInt64(std::int64_t fallback = 0) const noexcept;
    double AsDouble(double fallback = 0.0) const noexcept;
    std::string AsString(std::string fallback = {}) const;

    /// std::nullopt when the value is not a number or is out of range.
    /// Decimal/exponent tokens ("1.9", "1e3") are accepted and truncated
    /// toward zero, like Go's int(float64) conversion.
    std::optional<std::int64_t> TryInt64() const noexcept;
    std::optional<double> TryDouble() const noexcept;

    /// The exact number token for Number values; empty otherwise.
    const std::string & NumberText() const noexcept;

    /// Number of elements for Array, members for Object, 0 otherwise.
    std::size_t Size() const noexcept;

    /// The underlying containers (empty when the value has another type).
    const Array & Items() const noexcept { return mArray; }
    const Object & Members() const noexcept { return mObject; }

    /// Object member lookup.  Find returns nullptr when absent or when this is
    /// not an object; Contains is the boolean form.  The non-const Find lets a
    /// caller overwrite a member in place.
    const JsonValue * Find(std::string_view key) const noexcept;
    JsonValue * Find(std::string_view key) noexcept;
    bool Contains(std::string_view key) const noexcept;

    /// Bounds-safe read-only access.  A missing object member, an out-of-range
    /// index or a wrong type yields a static Null value.
    const JsonValue & operator[](std::size_t index) const noexcept;
    const JsonValue & operator[](std::string_view key) const noexcept;

    /// Object mutators.  Set converts Null to an empty object first and
    /// replaces an existing key in place; it returns false for other types.
    bool Set(std::string key, JsonValue value);

    /// Array mutator.  Push converts Null to an empty array first; it returns
    /// false for other types.
    bool Push(JsonValue value);

    bool Erase(std::string_view key);

private:
    class Parser;

    Type mType = Type::Null;
    bool mBool = false;
    std::string mText; ///< String contents, or the exact Number token
    Array mArray;
    Object mObject;
};

} // namespace dxh::duwi
