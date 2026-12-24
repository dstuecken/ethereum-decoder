#ifndef ETHEREUM_DECODER_TYPES_H
#define ETHEREUM_DECODER_TYPES_H

#include <string>
#include <vector>
#include <variant>
#include <map>
#include <memory>

namespace ethereum_decoder {

using Bytes = std::vector<uint8_t>;
using Hash = std::string;
using Address = std::string;

struct ABIInput {
    std::string name;
    std::string type;
    bool indexed = false;
    std::vector<ABIInput> components;  // For tuple types
};

struct ABIEvent {
    std::string name;
    std::vector<ABIInput> inputs;
    bool anonymous = false;
    std::string signature;      // topic0: 0x-prefixed keccak256 of signatureText (computed)
    std::string signatureText;  // canonical "Name(type1,type2)" (computed)

    // Precomputed by ABIParser so decoding does not re-split the inputs for every log
    std::vector<ABIInput> indexedInputs;
    std::vector<ABIInput> dataInputs;
    std::vector<std::string> dataTypes;
};

struct ABI {
    std::vector<ABIEvent> events;
    std::map<std::string, ABIEvent> eventsBySignature;
};

struct LogEntry {
    Address address;
    std::vector<Hash> topics;
    std::string data;  // Hex string
};

// A value already rendered as compact JSON: tuples (structs), arrays of tuples and nested arrays, as
// positional JSON arrays with the same number rules as JsonDecoder::decodedLogToCompactJson.
struct RawJson {
    std::string json;
};

using DecodedValue = std::variant<
    std::string,
    uint64_t,
    int64_t,
    bool,
    std::vector<uint8_t>,
    std::vector<std::string>,
    std::map<std::string, std::string>,
    RawJson
>;

struct DecodedParam {
    std::string name;
    std::string type;
    DecodedValue value;
};

struct DecodedLog {
    std::string eventName;
    std::string eventSignature;      // topic0 hash
    std::string eventSignatureText;  // canonical "Name(type1,type2)"
    std::vector<DecodedParam> params;
    LogEntry rawLog;
};

struct DecodedLogRecord {
    std::string transactionHash;
    uint64_t blockNumber;
    uint32_t logIndex;
    std::string contractAddress;
    std::string eventName;
    std::string eventSignature;  // topic0 hash
    std::string signature;       // canonical "Name(type1,type2)"
    std::string args;

    // Optional context, filled by decode_clickhouse when the log query returns it
    uint32_t blockTimestamp = 0;    // unix seconds (log query column blockTimestamp / block_timestamp)
    uint64_t txIndex = 0;           // log query column txIndex / tx_index
    std::string topics[4];          // raw topics, "" when absent
    std::string data;               // raw data
    std::string abiName;            // NAME of the ABI row used for decoding
};

} // namespace ethereum_decoder

#endif // ETHEREUM_DECODER_TYPES_H