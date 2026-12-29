/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "duwi/JsonValue.h"

#include <charconv>
#include <cmath>
#include <cstdint>
#include <string>
#include <system_error>
#include <utility>

namespace dxh::duwi {
namespace {

constexpr std::size_t kMaxNestingDepth = 256;

bool IsJsonWhitespace(char c) noexcept
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

int HexDigit(char c) noexcept
{
    if (c >= '0' && c <= '9')
    {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f')
    {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F')
    {
        return c - 'A' + 10;
    }
    return -1;
}

/// Strict RFC 8259 / RFC 3629 UTF-8 check: no overlong sequences, no UTF-16
/// surrogates, no code points above U+10FFFF, no truncated sequences.
bool IsValidUtf8(std::string_view text) noexcept
{
    std::size_t i = 0;
    while (i < text.size())
    {
        const auto lead = static_cast<unsigned char>(text[i]);
        if (lead < 0x80)
        {
            ++i;
            continue;
        }

        std::size_t length      = 0;
        std::uint32_t codePoint = 0;
        if ((lead & 0xE0) == 0xC0)
        {
            length    = 2;
            codePoint = lead & 0x1F;
        }
        else if ((lead & 0xF0) == 0xE0)
        {
            length    = 3;
            codePoint = lead & 0x0F;
        }
        else if ((lead & 0xF8) == 0xF0)
        {
            length    = 4;
            codePoint = lead & 0x07;
        }
        else
        {
            return false;
        }

        if (i + length > text.size())
        {
            return false;
        }
        for (std::size_t j = 1; j < length; ++j)
        {
            const auto continuation = static_cast<unsigned char>(text[i + j]);
            if ((continuation & 0xC0) != 0x80)
            {
                return false;
            }
            codePoint = (codePoint << 6) | (continuation & 0x3F);
        }
        if ((length == 2 && codePoint < 0x80) || (length == 3 && codePoint < 0x800) ||
            (length == 4 && (codePoint < 0x10000 || codePoint > 0x10FFFF)) || (codePoint >= 0xD800 && codePoint <= 0xDFFF))
        {
            return false;
        }
        i += length;
    }
    return true;
}

void AppendUtf8(std::string & out, std::uint32_t codePoint)
{
    if (codePoint <= 0x7F)
    {
        out.push_back(static_cast<char>(codePoint));
    }
    else if (codePoint <= 0x7FF)
    {
        out.push_back(static_cast<char>(0xC0 | (codePoint >> 6)));
        out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
    }
    else if (codePoint <= 0xFFFF)
    {
        out.push_back(static_cast<char>(0xE0 | (codePoint >> 12)));
        out.push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
    }
    else
    {
        out.push_back(static_cast<char>(0xF0 | (codePoint >> 18)));
        out.push_back(static_cast<char>(0x80 | ((codePoint >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
    }
}

void AppendQuoted(std::string & out, std::string_view text)
{
    static constexpr char kHexDigits[] = "0123456789abcdef";

    out.push_back('"');
    for (const char item : text)
    {
        const auto c = static_cast<unsigned char>(item);
        switch (c)
        {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\b':
            out += "\\b";
            break;
        case '\f':
            out += "\\f";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (c < 0x20)
            {
                out += "\\u00";
                out.push_back(kHexDigits[(c >> 4) & 0x0F]);
                out.push_back(kHexDigits[c & 0x0F]);
            }
            else
            {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
}

void SerializeValue(const JsonValue & value, std::string & out)
{
    switch (value.GetType())
    {
    case JsonValue::Type::Null:
        out += "null";
        break;
    case JsonValue::Type::Bool:
        out += value.AsBool() ? "true" : "false";
        break;
    case JsonValue::Type::Number:
        out += value.NumberText();
        break;
    case JsonValue::Type::String:
        AppendQuoted(out, value.AsString());
        break;
    case JsonValue::Type::Array: {
        const JsonValue::Array & items = value.Items();
        out.push_back('[');
        for (std::size_t i = 0; i < items.size(); ++i)
        {
            if (i != 0)
            {
                out.push_back(',');
            }
            SerializeValue(items[i], out);
        }
        out.push_back(']');
        break;
    }
    case JsonValue::Type::Object: {
        const JsonValue::Object & members = value.Members();
        out.push_back('{');
        for (std::size_t i = 0; i < members.size(); ++i)
        {
            if (i != 0)
            {
                out.push_back(',');
            }
            AppendQuoted(out, members[i].first);
            out.push_back(':');
            SerializeValue(members[i].second, out);
        }
        out.push_back('}');
        break;
    }
    }
}

void AppendIndent(std::string & out, int indentWidth, std::size_t depth)
{
    out.append(static_cast<std::size_t>(indentWidth) * depth, ' ');
}

void SerializePrettyValue(const JsonValue & value, std::string & out, int indentWidth, std::size_t depth)
{
    switch (value.GetType())
    {
    case JsonValue::Type::Array: {
        const JsonValue::Array & items = value.Items();
        if (items.empty())
        {
            out += "[]";
            break;
        }
        out += "[\n";
        for (std::size_t i = 0; i < items.size(); ++i)
        {
            AppendIndent(out, indentWidth, depth + 1);
            SerializePrettyValue(items[i], out, indentWidth, depth + 1);
            out += (i + 1 == items.size()) ? "\n" : ",\n";
        }
        AppendIndent(out, indentWidth, depth);
        out.push_back(']');
        break;
    }
    case JsonValue::Type::Object: {
        const JsonValue::Object & members = value.Members();
        if (members.empty())
        {
            out += "{}";
            break;
        }
        out += "{\n";
        for (std::size_t i = 0; i < members.size(); ++i)
        {
            AppendIndent(out, indentWidth, depth + 1);
            AppendQuoted(out, members[i].first);
            out += ": ";
            SerializePrettyValue(members[i].second, out, indentWidth, depth + 1);
            out += (i + 1 == members.size()) ? "\n" : ",\n";
        }
        AppendIndent(out, indentWidth, depth);
        out.push_back('}');
        break;
    }
    default:
        SerializeValue(value, out);
        break;
    }
}

std::string FormatDouble(double value)
{
    char buffer[64];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
    if (result.ec == std::errc())
    {
        return std::string(buffer, result.ptr);
    }
    return std::string();
}

} // namespace

// ---------------------------------------------------------------------------
// strict parser
// ---------------------------------------------------------------------------

class JsonValue::Parser
{
public:
    explicit Parser(std::string_view text) : mText(text) {}

    bool Parse(JsonValue & out)
    {
        if (!IsValidUtf8(mText))
        {
            mError = "input is not valid UTF-8";
            return false;
        }
        SkipWhitespace();
        if (!ParseValue(out, 0))
        {
            return false;
        }
        SkipWhitespace();
        if (mPos != mText.size())
        {
            return Fail("unexpected trailing characters");
        }
        return true;
    }

    const std::string & Error() const noexcept { return mError; }

private:
    bool Fail(const char * message)
    {
        if (mError.empty())
        {
            mError = message;
            mError += " at offset ";
            mError += std::to_string(mPos);
        }
        return false;
    }

    void SkipWhitespace() noexcept
    {
        while (mPos < mText.size() && IsJsonWhitespace(mText[mPos]))
        {
            ++mPos;
        }
    }

    bool ParseValue(JsonValue & out, std::size_t depth)
    {
        if (mPos >= mText.size())
        {
            return Fail("unexpected end of input");
        }
        const char c = mText[mPos];
        switch (c)
        {
        case '{':
            return ParseObject(out, depth);
        case '[':
            return ParseArray(out, depth);
        case '"': {
            std::string text;
            if (!ParseString(text))
            {
                return false;
            }
            out = JsonValue(std::move(text));
            return true;
        }
        case 't':
            return ParseLiteral("true", JsonValue(true), out);
        case 'f':
            return ParseLiteral("false", JsonValue(false), out);
        case 'n':
            return ParseLiteral("null", JsonValue(), out);
        default:
            if (c == '-' || (c >= '0' && c <= '9'))
            {
                return ParseNumber(out);
            }
            return Fail("unexpected character");
        }
    }

    bool ParseLiteral(std::string_view literal, JsonValue value, JsonValue & out)
    {
        if (mText.size() - mPos < literal.size() || mText.compare(mPos, literal.size(), literal) != 0)
        {
            return Fail("invalid literal");
        }
        mPos += literal.size();
        out = std::move(value);
        return true;
    }

    bool ParseObject(JsonValue & out, std::size_t depth)
    {
        if (depth >= kMaxNestingDepth)
        {
            return Fail("maximum nesting depth exceeded");
        }
        ++mPos; // '{'
        JsonValue object = JsonValue::MakeObject();
        SkipWhitespace();
        if (mPos < mText.size() && mText[mPos] == '}')
        {
            ++mPos;
            out = std::move(object);
            return true;
        }
        for (;;)
        {
            SkipWhitespace();
            if (mPos >= mText.size() || mText[mPos] != '"')
            {
                return Fail("expected object key string");
            }
            std::string key;
            if (!ParseString(key))
            {
                return false;
            }
            SkipWhitespace();
            if (mPos >= mText.size() || mText[mPos] != ':')
            {
                return Fail("expected ':' after object key");
            }
            ++mPos;
            SkipWhitespace();
            JsonValue value;
            if (!ParseValue(value, depth + 1))
            {
                return false;
            }
            object.Set(std::move(key), std::move(value));
            SkipWhitespace();
            if (mPos >= mText.size())
            {
                return Fail("unterminated object");
            }
            if (mText[mPos] == ',')
            {
                ++mPos;
                continue;
            }
            if (mText[mPos] == '}')
            {
                ++mPos;
                break;
            }
            return Fail("expected ',' or '}' in object");
        }
        out = std::move(object);
        return true;
    }

    bool ParseArray(JsonValue & out, std::size_t depth)
    {
        if (depth >= kMaxNestingDepth)
        {
            return Fail("maximum nesting depth exceeded");
        }
        ++mPos; // '['
        JsonValue array = JsonValue::MakeArray();
        SkipWhitespace();
        if (mPos < mText.size() && mText[mPos] == ']')
        {
            ++mPos;
            out = std::move(array);
            return true;
        }
        for (;;)
        {
            SkipWhitespace();
            JsonValue value;
            if (!ParseValue(value, depth + 1))
            {
                return false;
            }
            array.Push(std::move(value));
            SkipWhitespace();
            if (mPos >= mText.size())
            {
                return Fail("unterminated array");
            }
            if (mText[mPos] == ',')
            {
                ++mPos;
                continue;
            }
            if (mText[mPos] == ']')
            {
                ++mPos;
                break;
            }
            return Fail("expected ',' or ']' in array");
        }
        out = std::move(array);
        return true;
    }

    bool ParseString(std::string & out)
    {
        out.clear();
        ++mPos; // opening quote
        for (;;)
        {
            if (mPos >= mText.size())
            {
                return Fail("unterminated string");
            }
            const auto c = static_cast<unsigned char>(mText[mPos++]);
            if (c == '"')
            {
                return true;
            }
            if (c < 0x20)
            {
                return Fail("unescaped control character in string");
            }
            if (c != '\\')
            {
                out.push_back(static_cast<char>(c));
                continue;
            }
            if (mPos >= mText.size())
            {
                return Fail("unterminated escape sequence");
            }
            const char escape = mText[mPos++];
            switch (escape)
            {
            case '"':
                out.push_back('"');
                break;
            case '\\':
                out.push_back('\\');
                break;
            case '/':
                out.push_back('/');
                break;
            case 'b':
                out.push_back('\b');
                break;
            case 'f':
                out.push_back('\f');
                break;
            case 'n':
                out.push_back('\n');
                break;
            case 'r':
                out.push_back('\r');
                break;
            case 't':
                out.push_back('\t');
                break;
            case 'u': {
                std::uint32_t codePoint = 0;
                if (!ReadHex4(codePoint))
                {
                    return false;
                }
                if (codePoint >= 0xD800 && codePoint <= 0xDBFF)
                {
                    if (mPos + 2 > mText.size() || mText[mPos] != '\\' || mText[mPos + 1] != 'u')
                    {
                        return Fail("unpaired high surrogate");
                    }
                    mPos += 2;
                    std::uint32_t low = 0;
                    if (!ReadHex4(low))
                    {
                        return false;
                    }
                    if (low < 0xDC00 || low > 0xDFFF)
                    {
                        return Fail("invalid low surrogate");
                    }
                    codePoint = 0x10000 + ((codePoint - 0xD800) << 10) + (low - 0xDC00);
                }
                else if (codePoint >= 0xDC00 && codePoint <= 0xDFFF)
                {
                    return Fail("unpaired low surrogate");
                }
                AppendUtf8(out, codePoint);
                break;
            }
            default:
                return Fail("invalid escape sequence");
            }
        }
    }

    bool ReadHex4(std::uint32_t & out)
    {
        if (mPos + 4 > mText.size())
        {
            return Fail("truncated \\u escape");
        }
        std::uint32_t value = 0;
        for (int i = 0; i < 4; ++i)
        {
            const int digit = HexDigit(mText[mPos + static_cast<std::size_t>(i)]);
            if (digit < 0)
            {
                return Fail("invalid \\u escape");
            }
            value = (value << 4) | static_cast<std::uint32_t>(digit);
        }
        mPos += 4;
        out = value;
        return true;
    }

    bool ParseNumber(JsonValue & out)
    {
        const std::size_t start = mPos;
        if (mText[mPos] == '-')
        {
            ++mPos;
        }
        if (mPos >= mText.size())
        {
            return Fail("invalid number");
        }
        if (mText[mPos] == '0')
        {
            ++mPos;
        }
        else if (mText[mPos] >= '1' && mText[mPos] <= '9')
        {
            while (mPos < mText.size() && mText[mPos] >= '0' && mText[mPos] <= '9')
            {
                ++mPos;
            }
        }
        else
        {
            return Fail("invalid number");
        }

        if (mPos < mText.size() && mText[mPos] == '.')
        {
            ++mPos;
            if (mPos >= mText.size() || mText[mPos] < '0' || mText[mPos] > '9')
            {
                return Fail("invalid number fraction");
            }
            while (mPos < mText.size() && mText[mPos] >= '0' && mText[mPos] <= '9')
            {
                ++mPos;
            }
        }

        if (mPos < mText.size() && (mText[mPos] == 'e' || mText[mPos] == 'E'))
        {
            ++mPos;
            if (mPos < mText.size() && (mText[mPos] == '+' || mText[mPos] == '-'))
            {
                ++mPos;
            }
            if (mPos >= mText.size() || mText[mPos] < '0' || mText[mPos] > '9')
            {
                return Fail("invalid number exponent");
            }
            while (mPos < mText.size() && mText[mPos] >= '0' && mText[mPos] <= '9')
            {
                ++mPos;
            }
        }

        JsonValue number;
        number.mType = JsonValue::Type::Number;
        number.mText.assign(mText.data() + start, mPos - start);
        out = std::move(number);
        return true;
    }

    std::string_view mText;
    std::size_t mPos = 0;
    std::string mError;
};

// ---------------------------------------------------------------------------
// JsonValue
// ---------------------------------------------------------------------------

JsonValue::JsonValue(double value)
{
    if (!std::isfinite(value))
    {
        return; // Null: JSON has no NaN/Infinity
    }
    std::string text = FormatDouble(value);
    if (text.empty())
    {
        return;
    }
    mType = Type::Number;
    mText = std::move(text);
}

JsonValue::JsonValue(const char * value)
{
    if (value == nullptr)
    {
        return;
    }
    mType = Type::String;
    mText = value;
}

JsonValue JsonValue::MakeArray()
{
    JsonValue value;
    value.mType = Type::Array;
    return value;
}

JsonValue JsonValue::MakeObject()
{
    JsonValue value;
    value.mType = Type::Object;
    return value;
}

std::optional<JsonValue> JsonValue::Parse(std::string_view text, std::string * error)
{
    Parser parser(text);
    JsonValue value;
    if (!parser.Parse(value))
    {
        if (error != nullptr)
        {
            *error = parser.Error();
        }
        return std::nullopt;
    }
    return value;
}

std::string JsonValue::Serialize() const
{
    std::string out;
    SerializeValue(*this, out);
    return out;
}

std::string JsonValue::SerializePretty(int indentWidth) const
{
    if (indentWidth <= 0)
    {
        return Serialize();
    }
    std::string out;
    SerializePrettyValue(*this, out, indentWidth, 0);
    return out;
}

bool JsonValue::AsBool(bool fallback) const noexcept
{
    return mType == Type::Bool ? mBool : fallback;
}

std::int64_t JsonValue::AsInt64(std::int64_t fallback) const noexcept
{
    const std::optional<std::int64_t> value = TryInt64();
    return value.has_value() ? *value : fallback;
}

double JsonValue::AsDouble(double fallback) const noexcept
{
    const std::optional<double> value = TryDouble();
    return value.has_value() ? *value : fallback;
}

std::string JsonValue::AsString(std::string fallback) const
{
    return mType == Type::String ? mText : std::move(fallback);
}

std::optional<std::int64_t> JsonValue::TryInt64() const noexcept
{
    if (mType != Type::Number)
    {
        return std::nullopt;
    }

    std::int64_t integer = 0;
    const char * begin   = mText.data();
    const char * end     = begin + mText.size();
    const auto result    = std::from_chars(begin, end, integer);
    if (result.ec == std::errc() && result.ptr == end)
    {
        return integer;
    }

    // Decimal or exponent forms are accepted like Go's int(float64) conversion
    // (truncated toward zero), but only when the double can represent them
    // inside the int64 range.
    const std::optional<double> asDouble = TryDouble();
    if (!asDouble.has_value() || !std::isfinite(*asDouble))
    {
        return std::nullopt;
    }
    constexpr double kInt64Limit = 9223372036854775808.0; // 2^63
    if (*asDouble < -kInt64Limit || *asDouble >= kInt64Limit)
    {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(*asDouble);
}

std::optional<double> JsonValue::TryDouble() const noexcept
{
    if (mType != Type::Number)
    {
        return std::nullopt;
    }
    double value       = 0.0;
    const char * begin = mText.data();
    const char * end   = begin + mText.size();
    const auto result  = std::from_chars(begin, end, value);
    if (result.ec != std::errc() || result.ptr != end)
    {
        return std::nullopt;
    }
    return value;
}

const std::string & JsonValue::NumberText() const noexcept
{
    static const std::string kEmpty;
    return mType == Type::Number ? mText : kEmpty;
}

std::size_t JsonValue::Size() const noexcept
{
    if (mType == Type::Array)
    {
        return mArray.size();
    }
    if (mType == Type::Object)
    {
        return mObject.size();
    }
    return 0;
}

const JsonValue * JsonValue::Find(std::string_view key) const noexcept
{
    if (mType != Type::Object)
    {
        return nullptr;
    }
    for (const auto & member : mObject)
    {
        if (member.first == key)
        {
            return &member.second;
        }
    }
    return nullptr;
}

JsonValue * JsonValue::Find(std::string_view key) noexcept
{
    if (mType != Type::Object)
    {
        return nullptr;
    }
    for (auto & member : mObject)
    {
        if (member.first == key)
        {
            return &member.second;
        }
    }
    return nullptr;
}

bool JsonValue::Contains(std::string_view key) const noexcept
{
    return Find(key) != nullptr;
}

const JsonValue & JsonValue::operator[](std::size_t index) const noexcept
{
    static const JsonValue kNull;
    if (mType == Type::Array && index < mArray.size())
    {
        return mArray[index];
    }
    return kNull;
}

const JsonValue & JsonValue::operator[](std::string_view key) const noexcept
{
    const JsonValue * found = Find(key);
    static const JsonValue kNull;
    return found != nullptr ? *found : kNull;
}

bool JsonValue::Set(std::string key, JsonValue value)
{
    if (mType == Type::Null)
    {
        mType = Type::Object;
    }
    if (mType != Type::Object)
    {
        return false;
    }
    for (auto & member : mObject)
    {
        if (member.first == key)
        {
            member.second = std::move(value);
            return true;
        }
    }
    mObject.emplace_back(std::move(key), std::move(value));
    return true;
}

bool JsonValue::Push(JsonValue value)
{
    if (mType == Type::Null)
    {
        mType = Type::Array;
    }
    if (mType != Type::Array)
    {
        return false;
    }
    mArray.push_back(std::move(value));
    return true;
}

bool JsonValue::Erase(std::string_view key)
{
    if (mType != Type::Object)
    {
        return false;
    }
    for (std::size_t i = 0; i < mObject.size(); ++i)
    {
        if (mObject[i].first == key)
        {
            mObject.erase(mObject.begin() + static_cast<std::ptrdiff_t>(i));
            return true;
        }
    }
    return false;
}

} // namespace dxh::duwi
