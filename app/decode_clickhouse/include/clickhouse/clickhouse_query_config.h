#ifndef ETHEREUM_DECODER_CLICKHOUSE_QUERY_CONFIG_H
#define ETHEREUM_DECODER_CLICKHOUSE_QUERY_CONFIG_H

#include <string>
#include <vector>
#include <map>

// Forward declaration
namespace ethereum_decoder {
    struct DecodedLogRecord;
}

namespace decode_clickhouse {

class ClickHouseQueryConfig {
public:
    ClickHouseQueryConfig();
    ~ClickHouseQueryConfig() = default;

    // Load queries from configuration files or use defaults
    void loadFromFiles(const std::string& configDir = "resources/sql/");
    void loadDefaults();

    // Query getters
    std::string getLogStreamQuery() const { return logStreamQuery_; }
    std::string getContractABIQuery() const { return contractABIQuery_; }
    std::string getDecodedLogsInsertQuery() const { return decodedLogsInsertQuery_; }
    
    // ClickHouse settings
    const std::vector<std::string>& getAsyncInsertSettings() const { return asyncInsertSettings_; }

    // Query parameters
    size_t getPageSize() const { return pageSize_; }
    void setPageSize(size_t size) { pageSize_ = size; }

    // Format queries with parameters.
    // Keyset pagination: a log query that uses {AFTER_BLOCK}/{AFTER_LOG_INDEX}/{FIRST_PAGE} is paged by the
    // position of the last row of the previous page; a query with {OFFSET} uses LIMIT/OFFSET (slower on large ranges).
    std::string formatLogStreamQuery(uint64_t startBlock, uint64_t endBlock, size_t pageSize, size_t offset,
                                     bool firstPage = true, uint64_t afterBlock = 0, uint64_t afterLogIndex = 0) const;
    bool usesKeysetPagination() const;
    std::string formatContractABIQuery(const std::string& addressList) const;
    std::string formatDecodedLogsInsertQuery(const ethereum_decoder::DecodedLogRecord& log) const;

    // Decoded log insertion
    //   native (default): one native-protocol block insert per batch into decodedLogsTable()
    //   template: the per-row INSERT template from decoded_logs_insert.sql (legacy, slow)
    bool useTemplateInsert() const { return insertMode_ == "template"; }
    const std::string& decodedLogsTable() const { return decodedLogsTable_; }
    // (target column, record field) pairs; fields: transactionHash, blockNumber, logIndex, contractAddress,
    // eventName, eventSignature, signature, args, blockTimestamp, txIndex, topic0..topic3, data, abiName, insertedAt
    const std::vector<std::pair<std::string, std::string>>& decodedLogsColumns() const { return decodedLogsColumns_; }

private:
    std::string insertMode_ = "native";
    std::string decodedLogsTable_ = "decoded_logs";
    std::vector<std::pair<std::string, std::string>> decodedLogsColumns_;

    // SQL Query templates
    std::string logStreamQuery_;
    std::string contractABIQuery_;
    std::string decodedLogsInsertQuery_;

    // ClickHouse settings
    std::vector<std::string> asyncInsertSettings_;

    // Configuration parameters
    size_t pageSize_;

    // Helper methods
    void initializeDefaultQueries();
    void initializeDefaultSettings();
    std::string loadFileContent(const std::string& filepath) const;
};

} // namespace decode_clickhouse

#endif // ETHEREUM_DECODER_CLICKHOUSE_QUERY_CONFIG_H