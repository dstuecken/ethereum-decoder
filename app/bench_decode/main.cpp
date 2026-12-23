// bench_decode: single-thread decode throughput of the ethereum_decoder library on a realistic log mix
// (ERC-20 Transfer with 18-decimal amounts, Uniswap V3 Swap with negative int256 / uint160 / int24,
// an event with a dynamic string). Prints logs/s for decoding alone and for decoding + JSON.
//
//   ./bin/bench_decode [iterations]
#include "decoding/abi_parser.h"
#include "ethereum_decoder.h"
#include "json/json_decoder.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace ethereum_decoder;

static const char* ABI_JSON = R"([
 {"anonymous":false,"type":"event","name":"Transfer","inputs":[
   {"indexed":true,"name":"from","type":"address"},{"indexed":true,"name":"to","type":"address"},{"indexed":false,"name":"value","type":"uint256"}]},
 {"anonymous":false,"type":"event","name":"Swap","inputs":[
   {"indexed":true,"name":"sender","type":"address"},{"indexed":true,"name":"recipient","type":"address"},
   {"indexed":false,"name":"amount0","type":"int256"},{"indexed":false,"name":"amount1","type":"int256"},
   {"indexed":false,"name":"sqrtPriceX96","type":"uint160"},{"indexed":false,"name":"liquidity","type":"uint128"},
   {"indexed":false,"name":"tick","type":"int24"}]},
 {"anonymous":false,"type":"event","name":"NameSet","inputs":[
   {"indexed":true,"name":"node","type":"bytes32"},{"indexed":false,"name":"name","type":"string"},{"indexed":false,"name":"ids","type":"uint256[]"}]}
])";

static std::vector<LogEntry> sampleLogs() {
    LogEntry transfer;
    transfer.address = "0xa0b86991c6218b36c1d19d4a2e9eb0ce3606eb48";
    transfer.topics = {"0xddf252ad1be2c89b69c2b068fc378daa952ba7f163c4a11628f55a4df523b3ef",
                       "0x000000000000000000000000a9d1e08c7793af67e9d92fe308d5697fb81d3e43",
                       "0x00000000000000000000000077696bb39917c91a0c3908d577d5e322095425ca"};
    transfer.data = "0x0000000000000000000000000000000000000000000000056bc75e2d63100000";  // 100e18

    LogEntry swap;
    swap.address = "0x88e6a0c2ddd26feeb64f039a2c41296fcb3f5640";
    swap.topics = {"0xc42079f94a6350d7e6235f29174924f928cc2ac818eb64fed8004e115fbcca67",
                   "0x0000000000000000000000003fc91a3afd70395cd496c647d5a6cc9d4b2b7fad",
                   "0x0000000000000000000000003fc91a3afd70395cd496c647d5a6cc9d4b2b7fad"};
    swap.data = "0x"
                "fffffffffffffffffffffffffffffffffffffffffffffffffffffffe9c7e5b80"   // amount0 < 0
                "00000000000000000000000000000000000000000000000003a8bcb05c1d7a4f"   // amount1
                "000000000000000000000000000000000000476a3b8e9e5f5d2b54c0b2a4e8a1"   // sqrtPriceX96
                "0000000000000000000000000000000000000000000000013c1b3cbfb8d3e2a7"   // liquidity
                "fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffcf2c4";  // tick < 0

    LogEntry named;
    named.address = "0x00000000000c2e074ec69a0dfb2997ba6c7d2e1e";
    named.topics = {"", "0x93cdeb708b7545dc668eb9280176169d1c33cfd8ed6f04690a0bcc88a93fc4ae"};
    named.data = "0x"
                 "0000000000000000000000000000000000000000000000000000000000000040"
                 "0000000000000000000000000000000000000000000000000000000000000080"
                 "000000000000000000000000000000000000000000000000000000000000000b"
                 "766974616c696b2e657468000000000000000000000000000000000000000000"
                 "0000000000000000000000000000000000000000000000000000000000000002"
                 "0000000000000000000000000000000000000000000000000de0b6b3a7640000"
                 "00000000000000000000000000000000000000000000000000000000000f4240";
    return {transfer, swap, named};
}

int main(int argc, char** argv) {
    size_t iterations = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 200000;
    ABIParser parser;
    auto abi = parser.parseFromString(ABI_JSON);
    // the NameSet topic0 is computed from the ABI so the sample stays consistent
    std::string nameSetTopic;
    for (const auto& e : abi->events)
        if (e.name == "NameSet") nameSetTopic = e.signature;
    EthereumDecoder decoder(std::move(abi));
    auto logs = sampleLogs();
    logs[2].topics[0] = nameSetTopic;

    JsonDecoder json;
    size_t decoded = 0, bytes = 0;
    auto t0 = std::chrono::steady_clock::now();
    for (size_t i = 0; i < iterations; ++i)
        for (const auto& l : logs) decoded += decoder.decodeLog(l) ? 1 : 0;
    auto t1 = std::chrono::steady_clock::now();
    for (size_t i = 0; i < iterations; ++i)
        for (const auto& l : logs) bytes += json.decodedLogToJson(*decoder.decodeLog(l)).dump().size();
    auto t2 = std::chrono::steady_clock::now();
    size_t cbytes = 0;
    for (size_t i = 0; i < iterations; ++i)
        for (const auto& l : logs) cbytes += JsonDecoder::decodedLogToCompactJson(*decoder.decodeLog(l)).size();
    auto t3 = std::chrono::steady_clock::now();

    double n = static_cast<double>(iterations * logs.size());
    double a = std::chrono::duration<double>(t1 - t0).count(), b = std::chrono::duration<double>(t2 - t1).count();
    std::printf("logs: %.0f (decoded %zu)\n", n, decoded);
    std::printf("decode only:   %10.0f logs/s\n", n / a);
    std::printf("decode + JSON: %10.0f logs/s  (%zu JSON bytes)\n", n / b, bytes);
    std::printf("decode + compact JSON: %10.0f logs/s  (%zu bytes)\n", n / std::chrono::duration<double>(t3 - t2).count(), cbytes);
    auto sample = json.decodedLogToJson(*decoder.decodeLog(logs[1]));
    std::printf("sample: %s\n", sample["parameters"].dump().c_str());
    for (const auto& l : logs) std::printf("compact: %s\n", JsonDecoder::decodedLogToCompactJson(*decoder.decodeLog(l)).c_str());
    return 0;
}
