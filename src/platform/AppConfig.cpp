/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "platform/AppConfig.h"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "duwi/Crypto.h"
#include "platform/HostConfig.h"

namespace dxh::platform {
namespace {

constexpr std::string_view kAppConfigCryptoKey = "DUWI2020DUWI2020";
static_assert(kAppConfigCryptoKey.size() == 16, "the Go ResolveConfig AES-CBC key/IV is 16 bytes");

constexpr std::size_t kMaxNestingDepth = 64;

void SetError(AppConfigError * error, AppConfigLoadError code, std::string section, std::string field, std::string detail)
{
    if (error != nullptr)
    {
        error->code    = code;
        error->section = std::move(section);
        error->field   = std::move(field);
        error->detail  = std::move(detail);
    }
}

bool SyntaxFailure(AppConfigError * error, const std::string & section, std::string detail)
{
    SetError(error, AppConfigLoadError::kSyntax, section, std::string(), std::move(detail));
    return false;
}

std::string_view TrimView(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' || text.front() == '\n'))
    {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n'))
    {
        text.remove_suffix(1);
    }
    return text;
}

std::string Trim(std::string_view text)
{
    return std::string(TrimView(text));
}

/// Returns the offset of a YAML comment start, or text.size() when none.
/// '#' only starts a comment at the beginning of a token and outside quotes.
std::size_t CommentStart(std::string_view text)
{
    bool inSingle   = false;
    bool inDouble   = false;
    bool escaped    = false;
    bool tokenStart = true;
    for (std::size_t i = 0; i < text.size(); ++i)
    {
        const char c = text[i];
        if (inDouble)
        {
            if (escaped)
            {
                escaped = false;
            }
            else if (c == '\\')
            {
                escaped = true;
            }
            else if (c == '"')
            {
                inDouble = false;
            }
            continue;
        }
        if (inSingle)
        {
            if (c == '\'')
            {
                if (i + 1 < text.size() && text[i + 1] == '\'')
                {
                    ++i;
                }
                else
                {
                    inSingle = false;
                }
            }
            continue;
        }
        if (c == ' ' || c == '\t')
        {
            continue;
        }
        if (c == '#' && (i == 0 || text[i - 1] == ' ' || text[i - 1] == '\t'))
        {
            return i;
        }
        if (c == '"' && tokenStart)
        {
            inDouble   = true;
            tokenStart = false;
            continue;
        }
        if (c == '\'' && tokenStart)
        {
            inSingle   = true;
            tokenStart = false;
            continue;
        }
        if (c == '[' || c == ',')
        {
            tokenStart = true;
            continue;
        }
        tokenStart = false;
    }
    return text.size();
}

struct Node
{
    enum class Kind
    {
        kNull = 0,
        kScalar,
        kSequence,
        kMapping,
    };

    Kind kind = Kind::kNull;
    std::string key; ///< mapping entry name (empty for roots and sequence items)
    std::string scalar;
    bool quoted = false;
    std::vector<Node> items;    ///< sequence values
    std::vector<Node> children; ///< mapping entries, in document order

    const Node * Find(std::string_view name) const
    {
        for (const Node & child : children)
        {
            if (child.key == name)
            {
                return &child;
            }
        }
        return nullptr;
    }
};

struct Line
{
    std::size_t indent = 0;
    std::string text;
    int number = 0;
};

/// Splits a document into non-empty, non-comment logical lines. Tabs in
/// indentation are rejected (YAML does not allow them there).
bool CollectLines(std::string_view yaml, std::vector<Line> & lines, AppConfigError * error)
{
    std::size_t offset = 0;
    int lineNumber     = 0;
    while (offset <= yaml.size())
    {
        ++lineNumber;
        const std::size_t newline = yaml.find('\n', offset);
        const std::size_t length  = newline == std::string_view::npos ? yaml.size() - offset : newline - offset;
        std::string_view raw      = yaml.substr(offset, length);
        if (lineNumber == 1 && raw.size() >= 3 && static_cast<unsigned char>(raw[0]) == 0xEF &&
            static_cast<unsigned char>(raw[1]) == 0xBB && static_cast<unsigned char>(raw[2]) == 0xBF)
        {
            raw.remove_prefix(3);
        }
        if (!raw.empty() && raw.back() == '\r')
        {
            raw.remove_suffix(1);
        }

        std::size_t indent = 0;
        while (indent < raw.size() && raw[indent] == ' ')
        {
            ++indent;
        }
        std::string_view text = raw.substr(indent);
        while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
        {
            text.remove_suffix(1);
        }

        if (!text.empty())
        {
            if (text.front() == '\t')
            {
                return SyntaxFailure(error, std::string(),
                                     "tab character is not allowed for indentation (line " + std::to_string(lineNumber) + ")");
            }
            if (text.front() != '#' && !(indent == 0 && (text == "---" || text == "...")))
            {
                lines.push_back(Line{ indent, std::string(text), lineNumber });
            }
        }

        if (newline == std::string_view::npos)
        {
            break;
        }
        offset = newline + 1;
    }
    return true;
}

class YamlParser
{
public:
    YamlParser(const std::vector<Line> & lines, AppConfigError * error) : mLines(lines), mError(error) {}

    bool Parse(Node & root)
    {
        std::size_t position = 0;
        if (!ParseMapping(position, 0, 0, std::string(), root))
        {
            return false;
        }
        if (position != mLines.size())
        {
            return Fail(std::string(), "unexpected content at line " + std::to_string(mLines[position].number));
        }
        return true;
    }

private:
    bool Fail(const std::string & section, std::string detail) { return SyntaxFailure(mError, section, std::move(detail)); }

    bool ParseMapping(std::size_t & position, std::size_t indent, std::size_t depth, const std::string & section, Node & node)
    {
        if (depth > kMaxNestingDepth)
        {
            return Fail(section, "mapping nesting exceeds the supported limit");
        }
        node.kind = Node::Kind::kMapping;
        while (position < mLines.size())
        {
            const Line & line = mLines[position];
            if (line.indent < indent)
            {
                break;
            }
            if (line.indent > indent)
            {
                return Fail(section, "unexpected indentation at line " + std::to_string(line.number));
            }
            if (line.text == "-" || line.text.compare(0, 2, "- ") == 0)
            {
                return Fail(section, "block sequences are not supported (line " + std::to_string(line.number) + ")");
            }

            const std::size_t colon = line.text.find(':');
            if (colon == std::string::npos)
            {
                return Fail(section, "expected 'key: value' at line " + std::to_string(line.number));
            }
            std::string key = Trim(std::string_view(line.text).substr(0, colon));
            if (key.empty())
            {
                return Fail(section, "empty mapping key at line " + std::to_string(line.number));
            }

            std::string_view rest = std::string_view(line.text).substr(colon + 1);
            rest                  = rest.substr(0, CommentStart(rest));
            rest                  = TrimView(rest);
            ++position;

            Node value;
            if (rest.empty())
            {
                if (position < mLines.size() && mLines[position].indent > indent)
                {
                    const std::string childSection = depth == 0 ? key : section;
                    if (!ParseMapping(position, mLines[position].indent, depth + 1, childSection, value))
                    {
                        return false;
                    }
                }
            }
            else
            {
                if (!ParseInlineValue(rest, line.number, section, value))
                {
                    return false;
                }
                if (position < mLines.size() && mLines[position].indent > indent)
                {
                    return Fail(section,
                                "unexpected indentation after a scalar value at line " + std::to_string(mLines[position].number));
                }
            }

            for (const Node & child : node.children)
            {
                if (child.key == key)
                {
                    return Fail(section, "duplicate key '" + key + "' at line " + std::to_string(line.number));
                }
            }
            value.key = std::move(key);
            node.children.push_back(std::move(value));
        }
        return true;
    }

    bool ParseInlineValue(std::string_view text, int lineNumber, const std::string & section, Node & node)
    {
        text = TrimView(text);
        if (text.empty())
        {
            node.kind = Node::Kind::kNull;
            return true;
        }
        if (text.front() == '[')
        {
            return ParseFlowSequence(text, lineNumber, section, node);
        }
        if (text.front() == '{')
        {
            return Fail(section, "inline mappings are not supported (line " + std::to_string(lineNumber) + ")");
        }
        return ParseScalar(text, lineNumber, section, node);
    }

    bool ParseFlowSequence(std::string_view text, int lineNumber, const std::string & section, Node & node)
    {
        node.kind         = Node::Kind::kSequence;
        std::size_t index = 1;
        for (;;)
        {
            while (index < text.size() && (text[index] == ' ' || text[index] == '\t'))
            {
                ++index;
            }
            if (index >= text.size())
            {
                return Fail(section, "unterminated inline array (line " + std::to_string(lineNumber) + ")");
            }
            if (text[index] == ']')
            {
                ++index;
                break;
            }
            if (text[index] == ',')
            {
                return Fail(section, "empty item in inline array (line " + std::to_string(lineNumber) + ")");
            }
            if (text[index] == '[' || text[index] == '{')
            {
                return Fail(section, "nested inline collections are not supported (line " + std::to_string(lineNumber) + ")");
            }

            const std::size_t itemStart = index;
            bool inSingle               = false;
            bool inDouble               = false;
            bool escaped                = false;
            std::size_t end             = index;
            for (; end < text.size(); ++end)
            {
                const char c = text[end];
                if (inDouble)
                {
                    if (escaped)
                    {
                        escaped = false;
                    }
                    else if (c == '\\')
                    {
                        escaped = true;
                    }
                    else if (c == '"')
                    {
                        inDouble = false;
                    }
                    continue;
                }
                if (inSingle)
                {
                    if (c == '\'')
                    {
                        if (end + 1 < text.size() && text[end + 1] == '\'')
                        {
                            ++end;
                        }
                        else
                        {
                            inSingle = false;
                        }
                    }
                    continue;
                }
                if (c == '"' && end == itemStart)
                {
                    inDouble = true;
                    continue;
                }
                if (c == '\'' && end == itemStart)
                {
                    inSingle = true;
                    continue;
                }
                if (c == ',' || c == ']')
                {
                    break;
                }
                if (c == '[' || c == '{')
                {
                    return Fail(section, "nested inline collections are not supported (line " + std::to_string(lineNumber) + ")");
                }
            }
            if (end >= text.size())
            {
                return Fail(section, "unterminated inline array (line " + std::to_string(lineNumber) + ")");
            }

            const std::string_view itemText = TrimView(text.substr(itemStart, end - itemStart));
            if (itemText.empty())
            {
                return Fail(section, "empty item in inline array (line " + std::to_string(lineNumber) + ")");
            }
            Node item;
            if (!ParseScalar(itemText, lineNumber, section, item))
            {
                return false;
            }
            node.items.push_back(std::move(item));

            if (text[end] == ',')
            {
                index = end + 1;
                continue;
            }
            index = end + 1; // ']'
            break;
        }

        if (!TrimView(text.substr(index)).empty())
        {
            return Fail(section, "unexpected text after inline array (line " + std::to_string(lineNumber) + ")");
        }
        return true;
    }

    bool ParseScalar(std::string_view text, int lineNumber, const std::string & section, Node & node)
    {
        if (text.empty())
        {
            node.kind = Node::Kind::kNull;
            return true;
        }
        if (text.front() == '"' || text.front() == '\'')
        {
            return ParseQuotedScalar(text, lineNumber, section, node);
        }
        if (text.front() == '[' || text.front() == '{')
        {
            return Fail(section, "nested or inline collections are not supported here (line " + std::to_string(lineNumber) + ")");
        }
        switch (text.front())
        {
        case '&':
        case '*':
        case '!':
        case '|':
        case '>':
        case '%':
        case '@':
        case '`':
            return Fail(section, "unsupported YAML syntax (line " + std::to_string(lineNumber) + ")");
        default:
            break;
        }
        node.kind = Node::Kind::kScalar;
        node.scalar.assign(text);
        node.quoted = false;
        return true;
    }

    bool ParseQuotedScalar(std::string_view text, int lineNumber, const std::string & section, Node & node)
    {
        const char quote  = text.front();
        std::size_t index = 1;
        std::string value;
        if (quote == '\'')
        {
            while (index < text.size())
            {
                if (text[index] == '\'')
                {
                    if (index + 1 < text.size() && text[index + 1] == '\'')
                    {
                        value.push_back('\'');
                        index += 2;
                        continue;
                    }
                    ++index;
                    if (!TrimView(text.substr(index)).empty())
                    {
                        return Fail(section, "unexpected text after a quoted scalar (line " + std::to_string(lineNumber) + ")");
                    }
                    node.kind   = Node::Kind::kScalar;
                    node.scalar = std::move(value);
                    node.quoted = true;
                    return true;
                }
                value.push_back(text[index]);
                ++index;
            }
            return Fail(section, "unterminated single-quoted scalar (line " + std::to_string(lineNumber) + ")");
        }

        while (index < text.size())
        {
            const char c = text[index];
            if (c == '\\')
            {
                if (index + 1 >= text.size())
                {
                    return Fail(section, "unterminated escape sequence (line " + std::to_string(lineNumber) + ")");
                }
                const char escaped = text[index + 1];
                index += 2;
                switch (escaped)
                {
                case '"':
                    value.push_back('"');
                    break;
                case '\\':
                    value.push_back('\\');
                    break;
                case '/':
                    value.push_back('/');
                    break;
                case 'n':
                    value.push_back('\n');
                    break;
                case 't':
                    value.push_back('\t');
                    break;
                case 'r':
                    value.push_back('\r');
                    break;
                case 'b':
                    value.push_back('\b');
                    break;
                case 'f':
                    value.push_back('\f');
                    break;
                default:
                    return Fail(section,
                                "unsupported escape sequence in a double-quoted scalar (line " + std::to_string(lineNumber) + ")");
                }
                continue;
            }
            if (c == '"')
            {
                ++index;
                if (!TrimView(text.substr(index)).empty())
                {
                    return Fail(section, "unexpected text after a quoted scalar (line " + std::to_string(lineNumber) + ")");
                }
                node.kind   = Node::Kind::kScalar;
                node.scalar = std::move(value);
                node.quoted = true;
                return true;
            }
            value.push_back(c);
            ++index;
        }
        return Fail(section, "unterminated double-quoted scalar (line " + std::to_string(lineNumber) + ")");
    }

    const std::vector<Line> & mLines;
    AppConfigError * mError;
};

std::string FieldPath(const char * section, const char * key)
{
    return std::string(section) + "." + key;
}

bool FailField(AppConfigError * error, AppConfigLoadError code, const char * section, std::string field, std::string detail)
{
    SetError(error, code, section, std::move(field), std::move(detail));
    return false;
}

bool RequireString(const Node & sectionNode, const char * section, const char * key, std::string & out, AppConfigError * error)
{
    const std::string path = FieldPath(section, key);
    const Node * node      = sectionNode.Find(key);
    if (node == nullptr || node->kind == Node::Kind::kNull)
    {
        return FailField(error, AppConfigLoadError::kMissingField, section, path, "required field is missing");
    }
    if (node->kind != Node::Kind::kScalar)
    {
        return FailField(error, AppConfigLoadError::kTypeMismatch, section, path, "expected a scalar string");
    }
    out = node->scalar;
    return true;
}

// Missing field is acceptable and leaves the Go string zero value (""). A
// present non-scalar value is still a type error.
bool ReadOptionalString(const Node & sectionNode, const char * section, const char * key, std::string & out, AppConfigError * error)
{
    const std::string path = FieldPath(section, key);
    const Node * node      = sectionNode.Find(key);
    if (node == nullptr || node->kind == Node::Kind::kNull)
    {
        out.clear();
        return true;
    }
    if (node->kind != Node::Kind::kScalar)
    {
        return FailField(error, AppConfigLoadError::kTypeMismatch, section, path, "expected a scalar string");
    }
    out = node->scalar;
    return true;
}

bool ParseIntNode(const Node & node, int & out, std::string & detail)
{
    if (node.kind != Node::Kind::kScalar || node.quoted)
    {
        detail = node.quoted ? "expected an unquoted integer" : "expected an integer";
        return false;
    }
    long long parsed   = 0;
    const char * begin = node.scalar.data();
    const char * end   = begin + node.scalar.size();
    const auto result  = std::from_chars(begin, end, parsed);
    if (result.ec != std::errc() || result.ptr != end)
    {
        detail = "expected an integer";
        return false;
    }
    if (parsed < std::numeric_limits<int>::min() || parsed > std::numeric_limits<int>::max())
    {
        detail = "integer value is out of range";
        return false;
    }
    out = static_cast<int>(parsed);
    return true;
}

bool RequireInt(const Node & sectionNode, const char * section, const char * key, int & out, AppConfigError * error)
{
    const std::string path = FieldPath(section, key);
    const Node * node      = sectionNode.Find(key);
    if (node == nullptr || node->kind == Node::Kind::kNull)
    {
        return FailField(error, AppConfigLoadError::kMissingField, section, path, "required field is missing");
    }
    int value = 0;
    std::string detail;
    if (!ParseIntNode(*node, value, detail))
    {
        return FailField(error, AppConfigLoadError::kTypeMismatch, section, path, detail);
    }
    out = value;
    return true;
}

bool RequireIntArray(const Node & sectionNode, const char * section, const char * key, std::vector<int> & out,
                     AppConfigError * error)
{
    const std::string path = FieldPath(section, key);
    const Node * node      = sectionNode.Find(key);
    if (node == nullptr || node->kind == Node::Kind::kNull)
    {
        return FailField(error, AppConfigLoadError::kMissingField, section, path, "required field is missing");
    }
    if (node->kind != Node::Kind::kSequence)
    {
        return FailField(error, AppConfigLoadError::kTypeMismatch, section, path, "expected an inline array of integers");
    }
    out.clear();
    for (std::size_t i = 0; i < node->items.size(); ++i)
    {
        int value = 0;
        std::string detail;
        if (!ParseIntNode(node->items[i], value, detail))
        {
            return FailField(error, AppConfigLoadError::kTypeMismatch, section, path + "[" + std::to_string(i) + "]", detail);
        }
        out.push_back(value);
    }
    return true;
}

bool ParseSystemConfig(const Node & node, SystemConfig & config, AppConfigError * error)
{
    return RequireIntArray(node, "systemConfig", "logReportLevels", config.logReportLevels, error) &&
        RequireInt(node, "systemConfig", "httpServiceListenPort", config.httpServiceListenPort, error);
}

bool ParseDuwiApiConfig(const Node & node, DuwiApiConfig & config, AppConfigError * error)
{
    return RequireString(node, "duwiApiConfig", "appKey", config.appKey, error) &&
        RequireString(node, "duwiApiConfig", "secretKey", config.secretKey, error) &&
        RequireString(node, "duwiApiConfig", "appVersion", config.appVersion, error) &&
        RequireString(node, "duwiApiConfig", "clientVersion", config.clientVersion, error) &&
        RequireString(node, "duwiApiConfig", "clientModel", config.clientModel, error) &&
        ReadOptionalString(node, "duwiApiConfig", "clientId", config.clientId, error) &&
        RequireString(node, "duwiApiConfig", "apiUrl", config.apiUrl, error) &&
        RequireString(node, "duwiApiConfig", "healthCheckUrl", config.healthCheckUrl, error);
}

bool ParseDuwiRpsConfig(const Node & node, DuwiRpsConfig & config, AppConfigError * error)
{
    return RequireString(node, "duwiRpsconfig", "appKey", config.appKey, error) &&
        RequireString(node, "duwiRpsconfig", "secretKey", config.secretKey, error) &&
        RequireString(node, "duwiRpsconfig", "rpsScheme", config.rpsScheme, error) &&
        RequireString(node, "duwiRpsconfig", "rpsHost", config.rpsHost, error);
}

bool ParseDuwiSqliteConfig(const Node & node, DuwiSqliteConfig & config, AppConfigError * error)
{
    return RequireString(node, "duwiSqliteConfig", "schema", config.schema, error) &&
        RequireString(node, "duwiSqliteConfig", "path", config.path, error) &&
        RequireInt(node, "duwiSqliteConfig", "maxIdleConns", config.maxIdleConns, error) &&
        RequireInt(node, "duwiSqliteConfig", "connMaxLifetime", config.connMaxLifetime, error) &&
        RequireInt(node, "duwiSqliteConfig", "maxOpenConns", config.maxOpenConns, error);
}

bool ParseDuwiMqttBrokerConfig(const Node & node, DuwiMqttBrokerConfig & config, AppConfigError * error)
{
    return RequireString(node, "duwiMqttBrokerConfig", "host", config.host, error) &&
        RequireInt(node, "duwiMqttBrokerConfig", "port", config.port, error);
}

bool ParseLogHttpClientConfig(const Node & node, LogHttpClientConfig & config, AppConfigError * error)
{
    return RequireString(node, "logHttpClientConfig", "serverIp", config.serverIp, error) &&
        RequireInt(node, "logHttpClientConfig", "port", config.port, error) &&
        RequireString(node, "logHttpClientConfig", "secretKey", config.secretKey, error);
}

/// Looks up a top-level section. A missing or null optional section is
/// reported as absent (out == nullptr), never as an error.
bool RequireSection(const Node & root, const char * name, const Node *& out, bool required, AppConfigError * error)
{
    out = root.Find(name);
    if (out == nullptr || out->kind == Node::Kind::kNull)
    {
        out = nullptr;
        if (required)
        {
            SetError(error, AppConfigLoadError::kMissingSection, name, name, "required config section is missing");
            return false;
        }
        return true;
    }
    if (out->kind != Node::Kind::kMapping)
    {
        SetError(error, AppConfigLoadError::kTypeMismatch, name, name, "expected a mapping section");
        return false;
    }
    return true;
}

bool DecodeSecret(std::string & value, const char * section, const char * key, AppConfigError * error)
{
    const std::string path = FieldPath(section, key);
    if (value.empty())
    {
        return FailField(error, AppConfigLoadError::kEmptySecret, section, path,
                         "encrypted value is empty (Go ResolveConfig rejects an empty value)");
    }

    std::vector<std::uint8_t> ciphertext;
    if (!Base64Decode(value, ciphertext))
    {
        return FailField(error, AppConfigLoadError::kInvalidBase64, section, path, "invalid standard base64 value");
    }

    const duwi::Bytes keyBytes(kAppConfigCryptoKey.begin(), kAppConfigCryptoKey.end());
    duwi::Bytes plaintext;
    std::string cryptoError;
    if (!duwi::AesCbcPkcs7Decrypt(ciphertext, keyBytes, keyBytes, plaintext, &cryptoError))
    {
        return FailField(error, AppConfigLoadError::kDecryptFailed, section, path,
                         "AES-CBC/PKCS#7 decryption failed" + (cryptoError.empty() ? std::string() : ": " + cryptoError));
    }
    value.assign(plaintext.begin(), plaintext.end());
    return true;
}

bool ResolveAppConfigSecrets(AppConfig & config, AppConfigError * error)
{
    if (config.duwiApiConfig)
    {
        DuwiApiConfig & api = *config.duwiApiConfig;
        // Same condition and ordering as Go ResolveConfig: both strings are
        // checked before the first base64 decode is attempted.
        if (api.appKey.empty() || api.secretKey.empty())
        {
            const char * missing = api.appKey.empty() ? "appKey" : "secretKey";
            return FailField(error, AppConfigLoadError::kEmptySecret, "duwiApiConfig", FieldPath("duwiApiConfig", missing),
                             "DuwiApiConfig appKey and secretKey must both be non-empty");
        }
        if (!DecodeSecret(api.appKey, "duwiApiConfig", "appKey", error) ||
            !DecodeSecret(api.secretKey, "duwiApiConfig", "secretKey", error))
        {
            return false;
        }
    }

    if (config.duwiRpsConfig)
    {
        DuwiRpsConfig & rps = *config.duwiRpsConfig;
        if (rps.appKey.empty() || rps.secretKey.empty())
        {
            const char * missing = rps.appKey.empty() ? "appKey" : "secretKey";
            return FailField(error, AppConfigLoadError::kEmptySecret, "duwiRpsconfig", FieldPath("duwiRpsconfig", missing),
                             "DuwiRPSConfig appKey and secretKey must both be non-empty");
        }
        if (!DecodeSecret(rps.appKey, "duwiRpsconfig", "appKey", error) ||
            !DecodeSecret(rps.secretKey, "duwiRpsconfig", "secretKey", error))
        {
            return false;
        }
    }

    if (!config.logHttpClientConfig || config.logHttpClientConfig->secretKey.empty())
    {
        return FailField(error, AppConfigLoadError::kEmptySecret, "logHttpClientConfig", "logHttpClientConfig.secretKey",
                         "logHttpClientConfig secretKey is empty");
    }
    if (!DecodeSecret(config.logHttpClientConfig->secretKey, "logHttpClientConfig", "secretKey", error))
    {
        return false;
    }
    return true;
}

} // namespace

std::optional<AppConfig> ParseAppConfigYaml(std::string_view yaml, AppConfigError * error)
{
    if (error != nullptr)
    {
        *error = AppConfigError{};
    }

    std::vector<Line> lines;
    if (!CollectLines(yaml, lines, error))
    {
        return std::nullopt;
    }

    Node root;
    YamlParser parser(lines, error);
    if (!parser.Parse(root))
    {
        return std::nullopt;
    }

    AppConfig config;
    const Node * section = nullptr;

    if (!RequireSection(root, "systemConfig", section, false, error))
    {
        return std::nullopt;
    }
    if (section != nullptr)
    {
        SystemConfig value;
        if (!ParseSystemConfig(*section, value, error))
        {
            return std::nullopt;
        }
        config.systemConfig = std::move(value);
    }

    if (!RequireSection(root, "duwiApiConfig", section, true, error))
    {
        return std::nullopt;
    }
    {
        DuwiApiConfig value;
        if (!ParseDuwiApiConfig(*section, value, error))
        {
            return std::nullopt;
        }
        config.duwiApiConfig = std::move(value);
    }

    if (!RequireSection(root, "duwiRpsconfig", section, true, error))
    {
        return std::nullopt;
    }
    {
        DuwiRpsConfig value;
        if (!ParseDuwiRpsConfig(*section, value, error))
        {
            return std::nullopt;
        }
        config.duwiRpsConfig = std::move(value);
    }

    if (!RequireSection(root, "duwiSqliteConfig", section, false, error))
    {
        return std::nullopt;
    }
    if (section != nullptr)
    {
        DuwiSqliteConfig value;
        if (!ParseDuwiSqliteConfig(*section, value, error))
        {
            return std::nullopt;
        }
        config.duwiSqliteConfig = std::move(value);
    }

    if (!RequireSection(root, "duwiMqttBrokerConfig", section, false, error))
    {
        return std::nullopt;
    }
    if (section != nullptr)
    {
        DuwiMqttBrokerConfig value;
        if (!ParseDuwiMqttBrokerConfig(*section, value, error))
        {
            return std::nullopt;
        }
        config.duwiMqttBrokerConfig = std::move(value);
    }

    if (!RequireSection(root, "logHttpClientConfig", section, true, error))
    {
        return std::nullopt;
    }
    {
        LogHttpClientConfig value;
        if (!ParseLogHttpClientConfig(*section, value, error))
        {
            return std::nullopt;
        }
        config.logHttpClientConfig = std::move(value);
    }

    if (!ResolveAppConfigSecrets(config, error))
    {
        return std::nullopt;
    }
    return config;
}

std::optional<AppConfig> LoadAppConfigFile(const std::string & path, AppConfigError * error)
{
    if (error != nullptr)
    {
        *error = AppConfigError{};
    }
    std::ifstream input(path, std::ios::binary);
    if (!input)
    {
        SetError(error, AppConfigLoadError::kCannotRead, std::string(), path, "cannot read app config file");
        return std::nullopt;
    }
    const std::string yaml((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    if (input.bad())
    {
        SetError(error, AppConfigLoadError::kCannotRead, std::string(), path, "failed while reading app config file");
        return std::nullopt;
    }
    return ParseAppConfigYaml(yaml, error);
}

std::string ResolveSqliteDatabasePath(const DuwiSqliteConfig & sqliteConfig)
{
    if (sqliteConfig.path.empty())
    {
        return sqliteConfig.schema;
    }
    if (sqliteConfig.schema.empty())
    {
        return sqliteConfig.path;
    }
    std::string directory = sqliteConfig.path;
    while (directory.size() > 1 && directory.back() == '/')
    {
        directory.pop_back();
    }
    return directory + "/" + sqliteConfig.schema;
}

duwi::CloudApiOptions MakeCloudApiOptions(const AppConfig & config, const HostConfig & hostConfig)
{
    duwi::CloudApiOptions options;
    if (config.duwiApiConfig)
    {
        const DuwiApiConfig & api = *config.duwiApiConfig;
        options.baseUrl           = api.apiUrl;
        options.appKey            = api.appKey;
        options.appSecret         = api.secretKey;
        options.appVersion        = api.appVersion;
        options.clientVersion     = api.clientVersion;
        options.clientModel       = api.clientModel;
        options.healthCheckUrl    = api.healthCheckUrl;
    }
    options.hostSequence  = hostConfig.hostSequence;
    options.hostSecretKey = hostConfig.secretKey;
    return options;
}

} // namespace dxh::platform
