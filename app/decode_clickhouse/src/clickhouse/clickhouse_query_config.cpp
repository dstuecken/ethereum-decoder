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

void ClickHouseQueryConfig::loadFromFiles(const std::string& configDirIn) {
    std::string configDir = configDirIn;
    bool hasDecodedLogsSection = false;
    if (!configDir.empty() && configDir.back() != '/') configDir += '/';
    try {
        // Load configuration from JSON file
        std::string configPath = configDir + "config.json";
        std::ifstream configFile(configPath);
        if (configFile.is_open()) {
            nlohmann::json config;
            configFile >> config;
            
            // Table names are now defined in SQL files directly

            hasDecodedLogsSection = config.contains("decoded_logs");
            if (hasDecodedLogsSection) {
                const auto& d = config["decoded_logs"];
                insertMode_ = d.value("insert_mode", insertMode_);
                decodedLogsTable_ = d.value("table", decodedLogsTable_);
                if (d.contains("columns")) {
                    decodedLogsColumns_.clear();
                    for (const auto& [column, field] : d["columns"].items()) {
                        decodedLogsColumns_.emplace_back(column, field.get<std::string>());
                    }
                }
            }
            
            // Load pagination settings
            if (config.contains("pagination") && config["pagination"].contains("page_size")) {
                pageSize_ = config["pagination"]["page_size"];
            }
            
            spdlog::info("Loaded configuration from {}", configPath);
        } else {
            spdlog::warn("Config file {} not found, using defaults", configPath);
        }

        // Load SQL queries from files; a missing file keeps the built-in query
        auto loadIfPresent = [&](const std::string& name, std::string& target) {
            std::ifstream probe(configDir + name);
            if (probe.is_open()) {
                target = loadFileContent(configDir + name);
            }
        };
        loadIfPresent("log_stream.sql", logStreamQuery_);
        loadIfPresent("contract_abi.sql", contractABIQuery_);
        loadIfPresent("decoded_logs_insert.sql", decodedLogsInsertQuery_);
        if (!hasDecodedLogsSection) {
            // configurations written before native inserts existed keep their per-row INSERT template
            std::ifstream probe(configDir + "decoded_logs_insert.sql");
            if (probe.is_open()) {
                insertMode_ = "template";
                spdlog::info("No decoded_logs section in config.json: using the per-row insert template "
                             "(add \"decoded_logs\" to use fast native inserts)");
            }
        }

        // Load ClickHouse settings (used by the per-row template insert)
        std::string settingsContent;
        loadIfPresent("clickhouse_settings.sql", settingsContent);
        if (!settingsContent.empty()) {
            asyncInsertSettings_.clear();
            std::stringstream ss(settingsContent);
            std::string line;
            while (std::getline(ss, line)) {
                // Skip empty lines and comments
                if (line.empty() || line[0] == '-') continue;
                asyncInsertSettings_.push_back(line);
            }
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

// Escape for use inside a single-quoted ClickHouse string literal: backslashes too, since ClickHouse
// treats \ as an escape character (ABI names and decoded strings are untrusted input)
std::string escapeString(const std::string& str) {
    std::string escaped;
    escaped.reserve(str.size());
    for (char c : str) {
        if (c == '\'') {
            escaped += "\\'";
        } else if (c == '\\') {
            escaped += "\\\\";
        } else {
            escaped += c;
        }
    }
    return escaped;
}

} // namespace

std::string ClickHouseQueryConfig::formatLogStreamQuery(uint64_t startBlock, uint64_t endBlock,
                                                       size_t pageSize, size_t offset,
                                                       bool firstPage, uint64_t afterBlock, uint64_t afterLogIndex) const {
    std::string query = logStreamQuery_;
    
    replaceAll(query, "{START_BLOCK}", std::to_string(startBlock));
    replaceAll(query, "{END_BLOCK}", std::to_string(endBlock));
    replaceAll(query, "{PAGE_SIZE}", std::to_string(pageSize));
    replaceAll(query, "{OFFSET}", std::to_string(offset));
    replaceAll(query, "{FIRST_PAGE}", firstPage ? "1" : "0");
    replaceAll(query, "{AFTER_BLOCK}", std::to_string(afterBlock));
    replaceAll(query, "{AFTER_LOG_INDEX}", std::to_string(afterLogIndex));
    
    return query;
}

bool ClickHouseQueryConfig::usesKeysetPagination() const {
    return logStreamQuery_.find("{AFTER_BLOCK}") != std::string::npos;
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
    decodedLogsColumns_ = {
        {"transactionHash", "transactionHash"}, {"logIndex", "logIndex"}, {"contractAddress", "contractAddress"},
        {"eventName", "eventName"}, {"eventSignature", "eventSignature"}, {"signature", "signature"}, {"args", "args"}};

    logStreamQuery_ = R"(SELECT transactionHash, blockNumber, address, data, logIndex,
       topic0, topic1, topic2, topic3
FROM logs
WHERE blockNumber >= {START_BLOCK} AND blockNumber <= {END_BLOCK}
  AND blockNumber >= {AFTER_BLOCK}
  AND ({FIRST_PAGE} OR blockNumber > {AFTER_BLOCK} OR logIndex > {AFTER_LOG_INDEX})
  AND removed = 0
ORDER BY blockNumber, logIndex
LIMIT {PAGE_SIZE})";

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