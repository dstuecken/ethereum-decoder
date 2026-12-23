#include "../include/json/json_decoder.h"
#include <sstream>
#include <iomanip>

namespace ethereum_decoder {

nlohmann::json JsonDecoder::decodedValueToJson(const DecodedValue& value) {
    try {
        return std::visit([](const auto& val) -> nlohmann::json {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, std::string>) {
                return val;
            } else if constexpr (std::is_same_v<T, uint64_t>) {
                return std::to_string(val);
            } else if constexpr (std::is_same_v<T, int64_t>) {
                return std::to_string(val);
            } else if constexpr (std::is_same_v<T, bool>) {
                return val;
            } else if constexpr (std::is_same_v<T, std::vector<uint8_t>>) {
                std::stringstream ss;
                ss << "0x";
                for (uint8_t byte : val) {
                    ss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(byte);
                }
                return ss.str();
            } else if constexpr (std::is_same_v<T, std::vector<std::string>>) {
                return nlohmann::json(val);
            } else if constexpr (std::is_same_v<T, std::map<std::string, std::string>>) {
                return nlohmann::json(val);
            } else if constexpr (std::is_same_v<T, RawJson>) {
                return nlohmann::json::parse(val.json);
            } else {
                return "unknown_type";
            }
        }, value);
    } catch (const std::exception& e) {
        // Return error as string instead of throwing
        return "error: " + std::string(e.what());
    }
}

nlohmann::json JsonDecoder::decodedLogToJson(const DecodedLog& log) {
    try {
        nlohmann::json result;
        result["eventName"] = log.eventName;
        result["eventSignature"] = log.eventSignature;
        
        nlohmann::json params = nlohmann::json::array();
        for (const auto& param : log.params) {
            try {
                nlohmann::json paramJson;
                paramJson["name"] = param.name;
                paramJson["type"] = param.type;
                paramJson["value"] = decodedValueToJson(param.value);
                params.push_back(paramJson);
            } catch (const std::exception& param_e) {
                // If a specific parameter fails, add error info
                nlohmann::json paramJson;
                paramJson["name"] = param.name;
                paramJson["type"] = param.type;
                paramJson["value"] = "error: " + std::string(param_e.what());
                params.push_back(paramJson);
            }
        }
        result["parameters"] = params;
        
        // Simplify raw log - avoid potential issues with complex objects
        result["rawLog"] = {
            {"topics", log.rawLog.topics},
            {"data", log.rawLog.data},
            {"address", log.rawLog.address}
        };
        
        return result;
    } catch (const std::exception& e) {
        // Return minimal JSON with error information
        return nlohmann::json{
            {"eventName", log.eventName},
            {"eventSignature", log.eventSignature},
            {"error", "JSON serialization failed: " + std::string(e.what())},
            {"parametersCount", log.params.size()}
        };
    }
}

namespace {

void appendJsonString(std::string& out, const std::string& s) {
    static const char* HEX = "0123456789abcdef";
    out += '"';
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                default:
                    if (c < 0x20) {
                        out += "\\u00";
                        out += HEX[c >> 4];
                        out += HEX[c & 15];
                    } else {
                        out += static_cast<char>(c);
                    }
            }
            ++i;
            continue;
        }
        // validate one UTF-8 sequence; copy it if valid, else emit U+FFFD for the lead byte
        size_t len = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
        bool ok = len > 0 && i + len <= s.size();
        for (size_t k = 1; ok && k < len; ++k) ok = (static_cast<unsigned char>(s[i + k]) & 0xC0) == 0x80;
        if (ok) {
            unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
            if ((len == 2 && c < 0xC2) || (len == 3 && c == 0xE0 && c1 < 0xA0) || (len == 3 && c == 0xED && c1 > 0x9F) ||
                (len == 4 && (c > 0xF4 || (c == 0xF0 && c1 < 0x90) || (c == 0xF4 && c1 > 0x8F))))
                ok = false;  // overlong, surrogate or > U+10FFFF
        }
        if (ok) {
            out.append(s, i, len);
            i += len;
        } else {
            out += "\xEF\xBF\xBD";
            ++i;
        }
    }
    out += '"';
}

// decimal string -> JSON number when |v| <= 2^53-1, else JSON string
void appendJsonInteger(std::string& out, const std::string& dec) {
    static const std::string MAX_SAFE = "9007199254740991";
    bool neg = !dec.empty() && dec[0] == '-';
    size_t start = neg ? 1 : 0;
    while (start + 1 < dec.size() && dec[start] == '0') ++start;
    size_t digits = dec.size() - start;
    bool numeric = digits > 0;
    for (size_t i = start; numeric && i < dec.size(); ++i) numeric = dec[i] >= '0' && dec[i] <= '9';
    if (!numeric) {
        appendJsonString(out, dec);
        return;
    }
    bool safe = digits < MAX_SAFE.size() || (digits == MAX_SAFE.size() && dec.compare(start, digits, MAX_SAFE) <= 0);
    bool zero = digits == 1 && dec[start] == '0';
    std::string norm = (neg && !zero ? "-" : "") + dec.substr(start);
    if (safe) {
        out += norm;
    } else {
        out += '"';
        out += norm;
        out += '"';
    }
}

bool isIntegerType(const std::string& type) {
    return type.compare(0, 4, "uint") == 0 || type.compare(0, 3, "int") == 0;
}

void appendCompactValue(std::string& out, const std::string& type, const DecodedValue& value) {
    static const char* HEX = "0123456789abcdef";
    const bool isArray = !type.empty() && type.back() == ']';
    if (const auto* s = std::get_if<std::string>(&value)) {
        if (isIntegerType(type) && !isArray) appendJsonInteger(out, *s);
        else appendJsonString(out, *s);
    } else if (const auto* b = std::get_if<bool>(&value)) {
        out += *b ? "true" : "false";
    } else if (const auto* u = std::get_if<uint64_t>(&value)) {
        appendJsonInteger(out, std::to_string(*u));
    } else if (const auto* i = std::get_if<int64_t>(&value)) {
        appendJsonInteger(out, std::to_string(*i));
    } else if (const auto* bytes = std::get_if<std::vector<uint8_t>>(&value)) {
        out += "\"0x";
        for (uint8_t x : *bytes) {
            out += HEX[x >> 4];
            out += HEX[x & 15];
        }
        out += '"';
    } else if (const auto* arr = std::get_if<std::vector<std::string>>(&value)) {
        const bool ints = isIntegerType(type);
        out += '[';
        for (size_t k = 0; k < arr->size(); ++k) {
            if (k) out += ',';
            if (ints) appendJsonInteger(out, (*arr)[k]);
            else appendJsonString(out, (*arr)[k]);
        }
        out += ']';
    } else if (const auto* raw = std::get_if<RawJson>(&value)) {
        out += raw->json;
    } else if (const auto* m = std::get_if<std::map<std::string, std::string>>(&value)) {
        out += '{';
        bool first = true;
        for (const auto& [k, v] : *m) {
            if (!first) out += ',';
            first = false;
            appendJsonString(out, k);
            out += ':';
            appendJsonString(out, v);
        }
        out += '}';
    } else {
        out += "null";
    }
}

}  // namespace

void JsonDecoder::appendJsonString(std::string& out, const std::string& s) {
    ::ethereum_decoder::appendJsonString(out, s);
}

void JsonDecoder::appendJsonInteger(std::string& out, const std::string& decimal) {
    ::ethereum_decoder::appendJsonInteger(out, decimal);
}

std::string JsonDecoder::decodedLogToCompactJson(const DecodedLog& log) {
    std::string out;
    out.reserve(64 + log.params.size() * 64);
    out += '{';
    for (size_t k = 0; k < log.params.size(); ++k) {
        const auto& p = log.params[k];
        if (k) out += ',';
        appendJsonString(out, p.name.empty() ? "arg" + std::to_string(k) : p.name);
        out += ':';
        appendCompactValue(out, p.type, p.value);
    }
    out += '}';
    return out;
}

} // namespace ethereum_decoder
