#include "include/clickhouse/clickhouse_query_config.h"
#include "../../../ethereum_decoder/include/ethereum_decoder.h"
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <algorithm>
#include <spdlog/spdlog.h>
#include <nlohmann/json.hpp>

namespace decode_clickhouse {

ClickHouseQueryConfig::ClickHouseQueryConfig()
    : pageSize_(25000) {
    loadDefaults();
}

void ClickHouseQueryConfig::loadFromFiles(const std::string& configDir) {
    try {
        // Load configuration from JSON file
        std::string configPath = configDir + "config.json";
        std::ifstream configFile(configPath);
        if (configFile.is_open()) {
            nlohmann::json config;
            configFile >> config;
            
            // Table names are now defined in SQL files directly
            
            // Load pagination settings
            if (config.contains("pagination") && config["pagination"].contains("page_size")) {
                pageSize_ = config["pagination"]["page_size"];
            }
            
            spdlog::info("Loaded configuration from {}", configPath);
        } else {
            spdlog::warn("Config file {} not found, using defaults", configPath);
        }

        // Load SQL queries from files
        logStreamQuery_ = loadFileContent(configDir + "log_stream.sql");
        contractABIQuery_ = loadFileContent(configDir + "contract_abi.sql");
        decodedLogsInsertQuery_ = loadFileContent(configDir + "decoded_logs_insert.sql");
        
        // Load ClickHouse settings
        std::string settingsContent = loadFileContent(configDir + "clickhouse_settings.sql");
        asyncInsertSettings_.clear();
        std::stringstream ss(settingsContent);
        std::string line;
        while (std::getline(ss, line)) {
            // Skip empty lines and comments
            if (line.empty() || line[0] == '-') continue;
            asyncInsertSettings_.push_back(line);
        }
        
        
        spdlog::info("Loaded SQL queries from {}", configDir);
    } catch (const std::exception& e) {
        spdlog::warn("Failed to load queries from files: {}, falling back to defaults", e.what());
        loadDefaults();
    }
}

void ClickHouseQueryConfig::loadDefaults() {
    initializeDefaultQueries();
    initializeDefaultSettings();
}

namespace {

// Replace every occurrence of placeholder in str with value. Searching resumes after the
// inserted value, so a value that contains the placeholder is not substituted again.
void replaceAll(std::string& str, std::string_view placeholder, const std::string& value) {
    size_t pos = 0;
    while ((pos = str.find(placeholder, pos)) != std::string::npos) {
        str.replace(pos, placeholder.size(), value);
        pos += value.size();
    }
}

// Escape single quotes for use inside a single-quoted SQL string literal
std::string escapeString(const std::string& str) {
    std::string escaped;
    escaped.reserve(str.size());
    for (char c : str) {
        if (c == '\'') {
            escaped += "''";
        } else {
            escaped += c;
        }
    }
    return escaped;
}

} // namespace

std::string ClickHouseQueryConfig::formatLogStreamQuery(uint64_t startBlock, uint64_t endBlock, 
                                                       size_t pageSize, size_t offset) const {
    std::string query = logStreamQuery_;
    
    replaceAll(query, "{START_BLOCK}", std::to_string(startBlock));
    replaceAll(query, "{END_BLOCK}", std::to_string(endBlock));
    replaceAll(query, "{PAGE_SIZE}", std::to_string(pageSize));
    replaceAll(query, "{OFFSET}", std::to_string(offset));
    
    return query;
}

std::string ClickHouseQueryConfig::formatContractABIQuery(const std::string& addressList) const {
    std::string query = contractABIQuery_;
    replaceAll(query, "{ADDRESS_LIST}", addressList);

    return query;
}

std::string ClickHouseQueryConfig::formatDecodedLogsInsertQuery(const ethereum_decoder::DecodedLogRecord& log) const {
    std::string query = decodedLogsInsertQuery_;
    replaceAll(query, "{transactionHash}", escapeString(log.transactionHash));
    replaceAll(query, "{logIndex}", std::to_string(log.logIndex));
    replaceAll(query, "{contractAddress}", escapeString(log.contractAddress));
    replaceAll(query, "{eventName}", escapeString(log.eventName));
    replaceAll(query, "{eventSignature}", escapeString(log.eventSignature));
    replaceAll(query, "{signature}", escapeString(log.signature));
    replaceAll(query, "{args}", escapeString(log.args));

    return query;
}

void ClickHouseQueryConfig::initializeDefaultQueries() {
    logStreamQuery_ = R"(SELECT transactionHash, blockNumber, address, data, logIndex,
       topic0, topic1, topic2, topic3
FROM logs
WHERE blockNumber >= {START_BLOCK} AND blockNumber <= {END_BLOCK}
  AND removed = 0
ORDER BY blockNumber, logIndex
LIMIT {PAGE_SIZE} OFFSET {OFFSET})";

    contractABIQuery_ = R"(SELECT ADDRESS, NAME, ABI, IMPLEMENTATION_ADDRESS
FROM decoded_contracts
WHERE (ADDRESS IN ({ADDRESS_LIST}) OR IMPLEMENTATION_ADDRESS IN ({ADDRESS_LIST}))
  AND ABI != '' AND ABI IS NOT NULL)";

    decodedLogsInsertQuery_ = R"(INSERT INTO decoded_logs (
    transactionHash,
    logIndex,
    contractAddress,
    eventName,
    eventSignature,
    signature,
    args
) VALUES ('{transactionHash}', {logIndex}, '{contractAddress}', '{eventName}', '{eventSignature}', '{signature}', '{args}'))";
}

void ClickHouseQueryConfig::initializeDefaultSettings() {
    asyncInsertSettings_ = {
        "SET async_insert = 1",
        "SET wait_for_async_insert = 0", 
        "SET async_insert_threads = 4",
        "SET async_insert_max_data_size = 100000000",
        "SET max_insert_block_size = 100000"
    };
}

std::string ClickHouseQueryConfig::loadFileContent(const std::string& filepath) const {
    std::ifstream file(filepath);
    if (!file.is_open()) {
        throw std::runtime_error("Cannot open file: " + filepath);
    }
    
    std::ostringstream ss;
    ss << file.rdbuf();
    return ss.str();
}


} // namespace decode_clickhouse