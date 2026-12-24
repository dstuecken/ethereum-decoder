#include "include/clickhouse/clickhouse_ethereum.h"
#include <clickhouse/columns/date.h>
#include <clickhouse/columns/numeric.h>
#include <clickhouse/columns/string.h>
#include <spdlog/spdlog.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <sstream>
#include <thread>

namespace decode_clickhouse {

    ClickHouseEthereum::ClickHouseEthereum(ClickHouseClient& client)
        : client_(client) {
        queryConfig_.loadDefaults();
    }

    ClickHouseEthereum::ClickHouseEthereum(ClickHouseClient& client, const std::string& sqlConfigDir)
        : client_(client) {
        queryConfig_.loadFromFiles(sqlConfigDir);
    }

    namespace {

        // Integer value of row i of an integer, DateTime or Nullable column, 0 for NULL/unsupported
        uint64_t readUnsigned(const clickhouse::ColumnRef& col, size_t i) {
            using clickhouse::Type;
            auto column = col;
            if (column->GetType().GetCode() == Type::Nullable) {
                auto nullable = column->As<clickhouse::ColumnNullable>();
                if (nullable->IsNull(i)) return 0;
                column = nullable->Nested();
            }
            switch (column->GetType().GetCode()) {
                case Type::UInt64: return column->As<clickhouse::ColumnUInt64>()->At(i);
                case Type::UInt32: return column->As<clickhouse::ColumnUInt32>()->At(i);
                case Type::UInt16: return column->As<clickhouse::ColumnUInt16>()->At(i);
                case Type::UInt8: return column->As<clickhouse::ColumnUInt8>()->At(i);
                case Type::Int64: return static_cast<uint64_t>(column->As<clickhouse::ColumnInt64>()->At(i));
                case Type::Int32: return static_cast<uint64_t>(column->As<clickhouse::ColumnInt32>()->At(i));
                case Type::DateTime: return static_cast<uint64_t>(column->As<clickhouse::ColumnDateTime>()->At(i));
                default: return 0;
            }
        }

        // Value of row i of a String / Nullable(String) column, "" for NULL
        std::string readString(const clickhouse::ColumnRef& col, size_t i) {
            if (col->GetType().GetCode() == clickhouse::Type::Nullable) {
                auto nullable = col->As<clickhouse::ColumnNullable>();
                if (nullable->IsNull(i)) return "";
                auto nested = nullable->Nested()->As<clickhouse::ColumnString>();
                return nested ? std::string(nested->At(i)) : "";
            }
            auto str = col->As<clickhouse::ColumnString>();
            return str ? std::string(str->At(i)) : "";
        }

        // Converts one result block of the log query into LogRecords. The first nine columns are read by
        // position (transactionHash, blockNumber, address, data, logIndex, topic0..topic3); optional
        // context columns are read by name.
        void appendLogRecords(const clickhouse::Block& block, std::vector<LogRecord>& out) {
            const size_t columns = block.GetColumnCount();
            std::optional<size_t> tsCol, txIndexCol;
            for (size_t c = 0; c < columns; ++c) {
                const std::string& name = block.GetColumnName(c);
                if (name == "blockTimestamp" || name == "block_timestamp") tsCol = c;
                if (name == "txIndex" || name == "tx_index") txIndexCol = c;
            }
            out.reserve(out.size() + block.GetRowCount());
            for (size_t i = 0; i < block.GetRowCount(); ++i) {
                try {
                    LogRecord log;
                    log.transactionHash = readString(block[0], i);
                    log.blockNumber = readUnsigned(block[1], i);
                    log.address = readString(block[2], i);
                    log.data = readString(block[3], i);
                    log.logIndex = readUnsigned(block[4], i);
                    if (columns > 5) log.topic0 = readString(block[5], i);
                    if (columns > 6) log.topic1 = readString(block[6], i);
                    if (columns > 7) log.topic2 = readString(block[7], i);
                    if (columns > 8) log.topic3 = readString(block[8], i);
                    if (tsCol) log.blockTimestamp = static_cast<uint32_t>(readUnsigned(block[*tsCol], i));
                    if (txIndexCol) log.txIndex = readUnsigned(block[*txIndexCol], i);
                    out.push_back(std::move(log));
                } catch (const std::exception& e) {
                    spdlog::error("Error processing row {}: {}", i, e.what());
                }
            }
        }

        // A connection whose query failed may be mid-protocol (e.g. after a receive timeout): reconnect it
        // before it goes back to the pool
        void resetQuietly(const std::shared_ptr<clickhouse::Client>& client) {
            try {
                client->ResetConnection();
            } catch (const std::exception& e) {
                spdlog::warn("Reconnect after a failed query failed too (will retry on next use): {}", e.what());
            }
        }

        void logStreamError(const std::string& error_msg) {
            if (error_msg.find("OpenSSL error") != std::string::npos ||
                error_msg.find("SSL") != std::string::npos ||
                error_msg.find("certificate") != std::string::npos ||
                error_msg.find("unexpected eof") != std::string::npos) {
                spdlog::error("SSL Connection Error: {}", error_msg);
                spdlog::error("Suggestions:");
                spdlog::error("  - Verify ClickHouse Cloud connection parameters");
                spdlog::error("  - Check if port 9440 is correct for native secure connections");
                spdlog::error("  - Ensure your IP is whitelisted in ClickHouse Cloud");
                spdlog::error("  - Try reducing the block range if the query is too large");
            } else {
                spdlog::error("Failed to stream logs: {}", error_msg);
            }
        }

    } // namespace

    bool ClickHouseEthereum::streamLogs(uint64_t startBlock, uint64_t endBlock,
                                       std::function<void(std::vector<LogRecord>&, size_t pageNumber, size_t totalProcessed)> callback) {
        const size_t PAGE_SIZE = queryConfig_.getPageSize();
        const bool keyset = queryConfig_.usesKeysetPagination();

        // The next page is fetched while the callback decodes the current one (at most one page ahead).
        std::mutex mutex;
        std::condition_variable cv;
        std::deque<std::vector<LogRecord>> ready;
        bool producerDone = false;
        bool producerFailed = false;
        bool consumerFailed = false;

        std::thread producer([&]() {
            auto client = client_.getPool()->getConnection();
            size_t offset = 0;
            bool firstPage = true;
            uint64_t afterBlock = 0, afterLogIndex = 0;
            try {
                while (true) {
                    std::vector<LogRecord> page;
                    std::string queryStr = queryConfig_.formatLogStreamQuery(startBlock, endBlock, PAGE_SIZE, offset,
                                                                             firstPage, afterBlock, afterLogIndex);
                    client->Select(queryStr, [&page](const clickhouse::Block& block) { appendLogRecords(block, page); });

                    const size_t rows = page.size();
                    if (rows > 0) {
                        afterBlock = page.back().blockNumber;
                        afterLogIndex = page.back().logIndex;
                    }
                    firstPage = false;
                    offset += PAGE_SIZE;

                    {
                        std::unique_lock<std::mutex> lock(mutex);
                        cv.wait(lock, [&] { return ready.empty() || consumerFailed; });
                        if (consumerFailed) break;
                        if (rows > 0) ready.push_back(std::move(page));
                    }
                    cv.notify_all();
                    if (rows < PAGE_SIZE) break;
                }
            } catch (const std::exception& e) {
                logStreamError(e.what());
                resetQuietly(client);
                std::lock_guard<std::mutex> lock(mutex);
                producerFailed = true;
            }
            client_.getPool()->returnConnection(client);
            {
                std::lock_guard<std::mutex> lock(mutex);
                producerDone = true;
            }
            cv.notify_all();
        });

        size_t totalProcessed = 0;
        size_t pageNumber = 0;
        try {
            while (true) {
                std::vector<LogRecord> page;
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    cv.wait(lock, [&] { return !ready.empty() || producerDone; });
                    if (ready.empty()) break;
                    page = std::move(ready.front());
                    ready.pop_front();
                }
                cv.notify_all();  // let the producer fetch the next page now
                totalProcessed += page.size();
                ++pageNumber;
                callback(page, pageNumber, totalProcessed);
            }
        } catch (...) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                consumerFailed = true;
            }
            cv.notify_all();
            producer.join();
            throw;
        }
        producer.join();
        spdlog::info("Completed streaming {} total logs across {} pages ({} pagination)", totalProcessed, pageNumber,
                     keyset ? "keyset" : "offset");
        return !producerFailed;
    }

    std::map<std::string, ContractABI> ClickHouseEthereum::getBatchContractABI(const std::vector<std::string> &addresses) {
        std::map<std::string, ContractABI> contractMap;
        getBatchContractABI(addresses, contractMap, addresses.size() ? addresses.size() : 1);
        return contractMap;
    }

    bool ClickHouseEthereum::getBatchContractABI(const std::vector<std::string> &all,
                                                 std::map<std::string, ContractABI> &contractMap, size_t chunkSize) {
        bool ok = true;
        for (size_t start = 0; start < all.size(); start += chunkSize) {
            std::vector<std::string> addresses(all.begin() + start, all.begin() + std::min(all.size(), start + chunkSize));
            auto client = client_.getPool()->getConnection();
            try {
                std::ostringstream addressList;
                for (size_t i = 0; i < addresses.size(); ++i) {
                    if (i > 0) addressList << ",";
                    addressList << "'" << addresses[i] << "'";
                }

                // Use configurable query
                std::string queryStr = queryConfig_.formatContractABIQuery(addressList.str());

                std::map<std::string, ContractABI> viaImplementation;
                client->Select(queryStr, [&contractMap, &viaImplementation](const clickhouse::Block &block) {
                    for (size_t i = 0; i < block.GetRowCount(); ++i) {
                        ContractABI contract;
                        contract.address = readString(block[0], i);
                        contract.name = readString(block[1], i);
                        contract.abi = readString(block[2], i);
                        contract.implementationAddress = readString(block[3], i);

                        if (!contract.implementationAddress.empty()) {
                            viaImplementation.emplace(contract.implementationAddress, contract);
                        }
                        contractMap[contract.address] = std::move(contract);
                    }
                });
                // a row's own ADDRESS always wins over an ABI reached through another row's IMPLEMENTATION_ADDRESS
                for (auto& [address, contract] : viaImplementation) {
                    contractMap.emplace(address, std::move(contract));
                }
            } catch (const std::exception &e) {
                spdlog::error("Failed to batch fetch contract ABIs: {}", e.what());
                resetQuietly(client);
                ok = false;
            }
            client_.getPool()->returnConnection(client);
        }
        return ok;
    }

    namespace {

        // One output column of the native insert, filled from a DecodedLogRecord field
        struct OutputColumn {
            std::string name;
            clickhouse::ColumnRef column;
            std::function<void(const ethereum_decoder::DecodedLogRecord&)> append;
        };

        std::optional<OutputColumn> makeOutputColumn(const std::string& name, const std::string& field, int64_t nowMs) {
            using ethereum_decoder::DecodedLogRecord;
            OutputColumn out{name, nullptr, nullptr};
            auto stringField = [&](std::function<const std::string&(const DecodedLogRecord&)> get) {
                auto col = std::make_shared<clickhouse::ColumnString>();
                out.column = col;
                out.append = [col, get](const DecodedLogRecord& r) { col->Append(get(r)); };
            };
            auto uintField = [&](std::function<uint64_t(const DecodedLogRecord&)> get) {
                auto col = std::make_shared<clickhouse::ColumnUInt64>();
                out.column = col;
                out.append = [col, get](const DecodedLogRecord& r) { col->Append(get(r)); };
            };
            if (field == "transactionHash") stringField([](const DecodedLogRecord& r) -> const std::string& { return r.transactionHash; });
            else if (field == "contractAddress") stringField([](const DecodedLogRecord& r) -> const std::string& { return r.contractAddress; });
            else if (field == "eventName") stringField([](const DecodedLogRecord& r) -> const std::string& { return r.eventName; });
            else if (field == "eventSignature") stringField([](const DecodedLogRecord& r) -> const std::string& { return r.eventSignature; });
            else if (field == "signature") stringField([](const DecodedLogRecord& r) -> const std::string& { return r.signature; });
            else if (field == "args") stringField([](const DecodedLogRecord& r) -> const std::string& { return r.args; });
            else if (field == "data") stringField([](const DecodedLogRecord& r) -> const std::string& { return r.data; });
            else if (field == "abiName") stringField([](const DecodedLogRecord& r) -> const std::string& { return r.abiName; });
            else if (field == "blockNumber") uintField([](const DecodedLogRecord& r) { return r.blockNumber; });
            else if (field == "logIndex") uintField([](const DecodedLogRecord& r) { return static_cast<uint64_t>(r.logIndex); });
            else if (field == "txIndex") uintField([](const DecodedLogRecord& r) { return r.txIndex; });
            else if (field == "blockTimestamp") {
                auto col = std::make_shared<clickhouse::ColumnDateTime>();
                out.column = col;
                out.append = [col](const DecodedLogRecord& r) { col->Append(static_cast<std::time_t>(r.blockTimestamp)); };
            } else if (field == "insertedAt") {
                auto col = std::make_shared<clickhouse::ColumnDateTime64>(3);
                out.column = col;
                out.append = [col, nowMs](const DecodedLogRecord&) { col->Append(nowMs); };
            } else if (field.size() == 6 && field.compare(0, 5, "topic") == 0 && field[5] >= '0' && field[5] <= '3') {
                const int k = field[5] - '0';
                auto values = std::make_shared<clickhouse::ColumnString>();
                auto nulls = std::make_shared<clickhouse::ColumnUInt8>();
                out.column = std::make_shared<clickhouse::ColumnNullable>(values, nulls);
                out.append = [values, nulls, k](const DecodedLogRecord& r) {
                    values->Append(r.topics[k]);
                    nulls->Append(r.topics[k].empty() ? 1 : 0);
                };
            } else {
                return std::nullopt;
            }
            return out;
        }

    } // namespace

    bool ClickHouseEthereum::insertDecodedLogs(const std::vector<ethereum_decoder::DecodedLogRecord> &decodedLogs) {
        if (decodedLogs.empty()) {
            return true;
        }

        auto client = client_.getPool()->getConnection();

        try {
            if (queryConfig_.useTemplateInsert()) {
                // Legacy: one INSERT statement per log from decoded_logs_insert.sql
                for (const auto& setting : queryConfig_.getAsyncInsertSettings()) {
                    client->Execute(setting);
                }
                for (const auto& log : decodedLogs) {
                    client->Execute(queryConfig_.formatDecodedLogsInsertQuery(log));
                }
            } else {
                // One native-protocol block: the columns of decoded_logs.columns in config.json
                const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::system_clock::now().time_since_epoch()).count();
                std::vector<OutputColumn> columns;
                for (const auto& [name, field] : queryConfig_.decodedLogsColumns()) {
                    auto c = makeOutputColumn(name, field, nowMs);
                    if (!c) {
                        throw std::runtime_error("Unknown field '" + field + "' for column '" + name + "' in decoded_logs.columns");
                    }
                    columns.push_back(std::move(*c));
                }
                for (const auto& log : decodedLogs) {
                    for (auto& c : columns) c.append(log);
                }
                clickhouse::Block block;
                for (auto& c : columns) block.AppendColumn(c.name, c.column);
                client->Insert(queryConfig_.decodedLogsTable(), block);
            }

            client_.getPool()->returnConnection(client);
            return true;
        } catch (const std::exception &e) {
            spdlog::error("Failed to insert decoded logs: {}", e.what());
            resetQuietly(client);
            client_.getPool()->returnConnection(client);
            return false;
        }
    }

} // namespace decode_clickhouse
