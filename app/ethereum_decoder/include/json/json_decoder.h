#ifndef ETHEREUM_DECODER_JSON_DECODER_H
#define ETHEREUM_DECODER_JSON_DECODER_H

#include "types.h"
#include <nlohmann/json.hpp>
#include <string>

namespace ethereum_decoder {

class JsonDecoder {
public:
    static nlohmann::json decodedValueToJson(const DecodedValue& value);
    static nlohmann::json decodedLogToJson(const DecodedLog& log);

    // Compact arguments object {"<param>": value, ...}, written directly (no nlohmann tree).
    // Integers up to 2^53-1 become JSON numbers and larger ones JSON strings, so every value
    // survives JavaScript and most JSON parsers; unnamed parameters are called arg<N>.
    // Invalid UTF-8 in decoded strings is replaced by U+FFFD so the output is always valid JSON.
    static std::string decodedLogToCompactJson(const DecodedLog& log);

    // Building blocks of the compact format (also used to render tuples while decoding)
    static void appendJsonString(std::string& out, const std::string& s);
    static void appendJsonInteger(std::string& out, const std::string& decimal);
};

} // namespace ethereum_decoder

#endif // ETHEREUM_DECODER_JSON_DECODER_H