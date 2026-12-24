#ifndef ETHEREUM_DECODER_ABI_PARSER_H
#define ETHEREUM_DECODER_ABI_PARSER_H

#include "types.h"
#include <nlohmann/json.hpp>
#include <string>
#include <memory>

namespace ethereum_decoder {

class ABIParser {
public:
    ABIParser() = default;
    ~ABIParser() = default;

    // Parse ABI from JSON string
    std::unique_ptr<ABI> parseFromString(const std::string& jsonStr);
    
    // Parse ABI from JSON file
    std::unique_ptr<ABI> parseFromFile(const std::string& filePath);

private:
    // Helper to parse individual event
    ABIEvent parseEvent(const nlohmann::json& eventJson);
    
    // Helper to parse input/output parameters
    ABIInput parseInput(const nlohmann::json& inputJson, int depth = 0);
    
    // Compute event signature hash
    std::string computeEventSignature(const ABIEvent& event);

    // Canonical "Name(type1,type2)" text the hash is computed from
    std::string computeEventSignatureText(const ABIEvent& event);
    
    // Create canonical type string for signature
    std::string getCanonicalType(const ABIInput& input);
    bool typesWithinLimits(const ABIEvent& event);
};

} // namespace ethereum_decoder

#endif // ETHEREUM_DECODER_ABI_PARSER_H