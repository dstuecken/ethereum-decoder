#include "include/decode_clickhouse_arg_parser.h"
#include "include/clickhouse/clickhouse_client.h"
#include "include/clickhouse/clickhouse_ethereum.h"
#include "../ethereum_decoder/include/decoding/abi_parser.h"
#include "../ethereum_decoder/include/ethereum_decoder.h"
#include "../ethereum_decoder/include/json/json_decoder.h"
#include "include/progress_display.h"
#include "include/log-writer/database_writer.h"
#include "include/log-writer/clickhouse_writer.h"
#include "include/parquet/parquet_database_writer.h"
#include <spdlog/spdlog.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <iostream>
#include <memory>
#include <thread>
#include <vector>
#include <atomic>
#include <mutex>
#include <map>
#include <set>
#include <chrono>
#include <sstream>
#include <unordered_map>

namespace decode_clickhouse
{
    int run(int argc, char* argv[])
    {
        try
        {
            DecodeClickhouseArgParser argParser;
            ClickHouseArgs args;

            try
            {
                args = argParser.parse(argc, argv);
            }
            catch (const std::exception& e)
            {
                std::cerr << "Error: " << e.what() << std::endl;
                argParser.printUsage(argv[0]);
                return 1;
            }

            if (args.showHelp)
            {
                argParser.printUsage(argv[0]);
                return 0;
            }

            try
            {
                auto file_sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(args.logFile, true);
                auto logger = std::make_shared<spdlog::logger>("file_logger", file_sink);

                spdlog::set_default_logger(logger);

                // Set log level based on command line argument
                if (args.logLevel == "debug")
                {
                    spdlog::set_level(spdlog::level::debug);
                }
                else if (args.logLevel == "info")
                {
                    spdlog::set_level(spdlog::level::info);
                }
                else if (args.logLevel == "warning")
                {
                    spdlog::set_level(spdlog::level::warn);
                }
                else if (args.logLevel == "error")
                {
                    spdlog::set_level(spdlog::level::err);
                }
                else
                {
                    // Default to info if somehow an invalid level got through
                    spdlog::set_level(spdlog::level::info);
                }

                spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] %v");

                logger->flush_on(spdlog::level::info);

                spdlog::info("Logging started to file: {} with level: {}", args.logFile, args.logLevel);
            }
            catch (const spdlog::spdlog_ex& ex)
            {
                std::cerr << "Log initialization failed: " << ex.what() << std::endl;
                return 1;
            }

            decode_clickhouse::ProgressDisplay progress;
            progress.start(args.blockRange.start, args.blockRange.end);
            progress.setStatus("Connecting...");

            std::this_thread::sleep_for(std::chrono::milliseconds(200));

            spdlog::info("ClickHouse Log Decoder");
            spdlog::info("=====================");
            spdlog::info("Host: {}", args.config.host);
            spdlog::info("Port: {}", args.config.port);
            spdlog::info("User: {}", args.config.user);
            spdlog::info("Database: {}", args.config.database);
            spdlog::info("Block range: {} - {}", args.blockRange.start, args.blockRange.end);
            spdlog::info("Parallel workers: {}", args.parallelWorkers);
            spdlog::info("Insert decoded logs: {}", args.insertDecodedLogs ? "enabled" : "disabled");
            spdlog::info("Output directory: {}", args.outputDir);
            spdlog::info("Output format: {}", args.useJsonOutput ? "JSON" : "Parquet");
            spdlog::info("Log file: {}", args.logFile);
            spdlog::info("Log level: {}", args.logLevel);
            spdlog::info("Logs page size: {}", args.logsPageSize);

            decode_clickhouse::ClickHouseClient clickhouseClient(args.config);
            decode_clickhouse::ClickHouseEthereum ethereum = args.sqlConfigDir.empty()
                ? decode_clickhouse::ClickHouseEthereum(clickhouseClient)
                : decode_clickhouse::ClickHouseEthereum(clickhouseClient, args.sqlConfigDir);

            // Configure page size from command line arguments
            ethereum.getQueryConfig().setPageSize(args.logsPageSize);

            try
            {
                if (!clickhouseClient.testConnection())
                {
                    throw std::runtime_error("ClickHouse connection test failed");
                }

                if (!args.sqlConfigDir.empty())
                {
                    spdlog::info("SQL config loaded from: {}", args.sqlConfigDir);
                }

                spdlog::info("- Connected to ClickHouse successfully");
                spdlog::info("  Connection info: {}", clickhouseClient.getConnectionInfo());
                spdlog::info("Starting streaming log processing from blocks {} to {}...", args.blockRange.start,
                             args.blockRange.end);
            }
            catch (const std::exception& e)
            {
                progress.stop();
                spdlog::error("Failed to create ClickHouse client: {}", e.what());
                return 1;
            }

            std::vector<std::unique_ptr<decode_clickhouse::DatabaseWriter>> writers;

            // File output (Parquet or JSON, one file per block) unless --no-files
            size_t batchSize = 1000 * static_cast<size_t>(args.parallelWorkers);
            if (args.writeFiles)
            {
                writers.push_back(std::make_unique<decode_clickhouse::ParquetDatabaseWriter>(
                    args.outputDir, batchSize, args.useJsonOutput));
            }

            // ClickHouse output: one batched insert per page (native block insert unless config.json says otherwise)
            std::atomic<size_t> totalInserted{0};
            std::atomic<size_t> totalInsertFailed{0};

            // Parsed decoders survive across pages; nullptr marks an address without a (usable) ABI
            std::unordered_map<std::string, std::shared_ptr<ethereum_decoder::EthereumDecoder>> decoderCache;
            // contracts with the same ABI text (factory-made pools, tokens, ...) share one parsed decoder
            std::unordered_map<std::string, std::shared_ptr<ethereum_decoder::EthereumDecoder>> decoderByAbi;
            std::unordered_map<std::string, std::string> abiNameCache;
            std::atomic<size_t> abiFetchFailures{0};

            std::atomic<size_t> totalProcessedLogs{0};
            std::atomic<size_t> totalDecodedLogs{0};
            std::set<uint64_t> processedBlocks;
            std::mutex processedBlocksMutex;

            progress.setStatus("Streaming & decoding logs");

            auto processPage = [&](std::vector<decode_clickhouse::LogRecord>& pageResults, size_t pageNumber,
                                   size_t totalProcessed)
            {
                // Track unique blocks in this page
                {
                    std::lock_guard<std::mutex> lock(processedBlocksMutex);
                    for (const auto& log : pageResults)
                    {
                        processedBlocks.insert(log.blockNumber);
                    }
                }

                size_t blocksProcessedCount = 0;
                {
                    std::lock_guard<std::mutex> lock(processedBlocksMutex);
                    blocksProcessedCount = processedBlocks.size();
                }

                progress.updateProgress(pageNumber, totalProcessed, totalDecodedLogs.load(), blocksProcessedCount);
                progress.setStatus("Decoding");

                spdlog::info("Processing page {} with {} logs (total fetched: {})", pageNumber, pageResults.size(),
                             totalProcessed);

                std::map<std::string, std::vector<decode_clickhouse::LogRecord*>> logsByContract;
                for (auto& log : pageResults)
                {
                    logsByContract[log.address].push_back(&log);
                }

                // Fetch and parse ABIs only for addresses not seen on an earlier page
                std::vector<std::string> newAddresses;
                for (const auto& [address, logs] : logsByContract)
                {
                    if (!decoderCache.count(address)) newAddresses.push_back(address);
                }
                if (!newAddresses.empty())
                {
                    std::map<std::string, decode_clickhouse::ContractABI> contractABIs;
                    const bool fetched = ethereum.getBatchContractABI(newAddresses, contractABIs);
                    if (!fetched)
                    {
                        // keep going with what was found, but don't remember the misses: a failed lookup is not
                        // "no ABI", and the run must not report success
                        ++abiFetchFailures;
                    }
                    ethereum_decoder::ABIParser abiParser;
                    for (const auto& address : newAddresses)
                    {
                        std::shared_ptr<ethereum_decoder::EthereumDecoder> decoder;
                        auto found = contractABIs.find(address);
                        if (found != contractABIs.end())
                        {
                            try
                            {
                                auto shared = decoderByAbi.find(found->second.abi);
                                if (shared != decoderByAbi.end())
                                {
                                    decoder = shared->second;
                                }
                                else
                                {
                                    decoder = std::make_shared<ethereum_decoder::EthereumDecoder>(
                                        abiParser.parseFromString(found->second.abi));
                                    decoderByAbi.emplace(found->second.abi, decoder);
                                }
                                abiNameCache[address] = found->second.name;
                            }
                            catch (const std::exception& e)
                            {
                                spdlog::error("Failed to parse ABI for contract {}: {}", address, e.what());
                            }
                        }
                        if (decoder || fetched) decoderCache[address] = decoder;
                    }
                    spdlog::debug("Fetched ABIs for {} new contracts ({} cached)", newAddresses.size(), decoderCache.size());
                }

                std::atomic<size_t> pageProcessedCount{0};
                std::atomic<size_t> pageDecodedCount{0};
                std::atomic<size_t> activeWorkerCount{0};

                // In-memory collection of decoded logs by block number
                std::map<uint64_t, std::vector<ethereum_decoder::DecodedLogRecord>> decodedLogsByBlock;
                std::mutex decodedLogsMutex;

                // Work items: the logs of one contract, large contracts split into slices so that a page
                // dominated by a few busy contracts still keeps every worker busy
                constexpr size_t SLICE = 4096;
                std::vector<std::pair<const std::string*, std::vector<decode_clickhouse::LogRecord*>>> workItems;
                for (auto& [address, logs] : logsByContract)
                {
                    for (size_t from = 0; from < logs.size(); from += SLICE)
                    {
                        workItems.emplace_back(&address, std::vector<decode_clickhouse::LogRecord*>(
                            logs.begin() + from, logs.begin() + std::min(logs.size(), from + SLICE)));
                    }
                }

                // Spawn workers, but no more than there are work items
                std::vector<std::thread> workers;
                size_t numWorkers = std::min(static_cast<size_t>(args.parallelWorkers), workItems.size());

                std::atomic<size_t> nextItem{0};

                for (size_t workerId = 0; workerId < numWorkers; ++workerId)
                {
                    workers.emplace_back([&]()
                    {
                        while (true)
                        {
                            const size_t item = nextItem.fetch_add(1);
                            if (item >= workItems.size())
                            {
                                break;
                            }
                            const std::string& contractAddress = *workItems[item].first;
                            const auto& contractLogs = workItems[item].second;
                            std::vector<ethereum_decoder::DecodedLogRecord> itemDecoded;

                            // Increment active worker count
                            ++activeWorkerCount;

                            // Check if we have ABI for this contract
                            auto cached = decoderCache.find(contractAddress);
                            ethereum_decoder::EthereumDecoder* decoderPtr =
                                cached == decoderCache.end() ? nullptr : cached->second.get();
                            if (!decoderPtr)
                            {
                                spdlog::debug("No ABI found for contract {}, skipping {} logs",
                                              contractAddress, contractLogs.size());
                                pageProcessedCount += contractLogs.size();
                                --activeWorkerCount; // Decrement before continuing
                                continue;
                            }
                            static const std::string noName;
                            auto nameIt = abiNameCache.find(contractAddress);  // read-only: workers run concurrently
                            const std::string& abiName = nameIt == abiNameCache.end() ? noName : nameIt->second;

                            try
                            {
                                ethereum_decoder::EthereumDecoder& decoder = *decoderPtr;
                                ethereum_decoder::JsonDecoder jsonDecoder;

                                for (auto* logPtr : contractLogs)
                                {
                                    ++pageProcessedCount;

                                    ethereum_decoder::LogEntry logEntry;
                                    logEntry.address = logPtr->address;
                                    logEntry.topics.clear();
                                    if (!logPtr->topic0.empty()) logEntry.topics.push_back(logPtr->topic0);
                                    if (!logPtr->topic1.empty()) logEntry.topics.push_back(logPtr->topic1);
                                    if (!logPtr->topic2.empty()) logEntry.topics.push_back(logPtr->topic2);
                                    if (!logPtr->topic3.empty()) logEntry.topics.push_back(logPtr->topic3);
                                    logEntry.data = logPtr->data;

                                    try
                                    {
                                        auto decodedLog = decoder.decodeLog(logEntry);
                                        // eventSignatureText is empty when the ABI has no event for this topic0 and the
                                        // library fell back to its built-in Transfer/Approval or UnknownEvent output
                                        if (!decodedLog || (args.onlyAbiEvents && decodedLog->eventSignatureText.empty()))
                                        {
                                            spdlog::debug("No matching ABI event for log at block {} index {}",
                                                          logPtr->blockNumber, logPtr->logIndex);
                                            continue;
                                        }

                                        ethereum_decoder::DecodedLogRecord decodedLogRecord;
                                        decodedLogRecord.transactionHash = logPtr->transactionHash;
                                        decodedLogRecord.blockNumber = logPtr->blockNumber;
                                        decodedLogRecord.logIndex = logPtr->logIndex;
                                        decodedLogRecord.contractAddress = logPtr->address;
                                        decodedLogRecord.eventName = decodedLog->eventName;
                                        decodedLogRecord.eventSignature = decodedLog->eventSignature;
                                        decodedLogRecord.signature = decodedLog->eventSignatureText;
                                        decodedLogRecord.blockTimestamp = logPtr->blockTimestamp;
                                        decodedLogRecord.txIndex = logPtr->txIndex;
                                        decodedLogRecord.topics[0] = logPtr->topic0;
                                        decodedLogRecord.topics[1] = logPtr->topic1;
                                        decodedLogRecord.topics[2] = logPtr->topic2;
                                        decodedLogRecord.topics[3] = logPtr->topic3;
                                        decodedLogRecord.data = logPtr->data;
                                        decodedLogRecord.abiName = abiName;

                                        try
                                        {
                                            decodedLogRecord.args = args.compactArgs
                                                ? ethereum_decoder::JsonDecoder::decodedLogToCompactJson(*decodedLog)
                                                : jsonDecoder.decodedLogToJson(*decodedLog).dump();
                                        }
                                        catch (const std::exception& json_e)
                                        {
                                            decodedLogRecord.args =
                                                "{\"error\": \"JSON conversion failed: " + std::string(json_e.what()) +
                                                "\"}";
                                        }

                                        // Collect locally; merged into the page result once per work item
                                        itemDecoded.push_back(std::move(decodedLogRecord));

                                        ++pageDecodedCount;
                                    }
                                    catch (const std::exception& e)
                                    {
                                        // Log decoding error for debugging
                                        spdlog::debug("Failed to decode log: {}", e.what());
                                    }
                                }
                            }
                            catch (const std::exception& e)
                            {
                                spdlog::error("Failed to decode logs of contract {}: {}", contractAddress, e.what());
                                --activeWorkerCount; // Decrement before continuing
                                continue;
                            }

                            if (!itemDecoded.empty())
                            {
                                std::lock_guard<std::mutex> lock(decodedLogsMutex);
                                for (auto& record : itemDecoded)
                                {
                                    decodedLogsByBlock[record.blockNumber].push_back(std::move(record));
                                }
                            }

                            // Decrement active worker count after processing
                            --activeWorkerCount;
                        }
                    });
                }

                // Update progress periodically while workers are running
                std::thread progressUpdater([&]()
                {
                    while (true)
                    {
                        size_t activeWorkers = activeWorkerCount.load();
                        if (activeWorkers == 0)
                        {
                            // Check if all workers have finished
                            bool allFinished = true;
                            for (const auto& worker : workers)
                            {
                                if (worker.joinable())
                                {
                                    allFinished = false;
                                    break;
                                }
                            }
                            if (allFinished) break;
                        }

                        size_t blocksCount = 0;
                        {
                            std::lock_guard<std::mutex> lock(processedBlocksMutex);
                            blocksCount = processedBlocks.size();
                        }

                        progress.updateProgress(pageNumber, totalProcessedLogs.load(), totalDecodedLogs.load(),
                                                blocksCount, activeWorkers);
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    }
                });

                for (auto& worker : workers)
                {
                    worker.join();
                }

                progressUpdater.join();

                totalProcessedLogs += pageProcessedCount;
                totalDecodedLogs += pageDecodedCount;

                // Now write all collected decoded logs to files in parallel
                if (!writers.empty() && !decodedLogsByBlock.empty())
                {
                    progress.setStatus("Flushing");
                    spdlog::info(
                        "Flushing {} decoded logs across {} blocks to files...",
                        pageDecodedCount.load(), decodedLogsByBlock.size()
                    );

                    // Index the blocks so writer threads can claim them by position
                    std::vector<const std::pair<const uint64_t, std::vector<ethereum_decoder::DecodedLogRecord>>*> blocks;
                    blocks.reserve(decodedLogsByBlock.size());
                    for (const auto& entry : decodedLogsByBlock)
                    {
                        blocks.push_back(&entry);
                    }

                    std::atomic<size_t> blocksWritten{0};
                    std::atomic<size_t> writeFailed{0};

                    // Create writer threads for parallel block writing
                    size_t numWriterThreads = std::min(static_cast<size_t>(args.parallelWorkers), blocks.size());
                    std::vector<std::thread> writerThreads;
                    std::atomic<size_t> blockIndex{0};

                    for (size_t i = 0; i < numWriterThreads; ++i)
                    {
                        writerThreads.emplace_back([&]()
                        {
                            while (true)
                            {
                                size_t idx = blockIndex.fetch_add(1);
                                if (idx >= blocks.size())
                                {
                                    break;
                                }

                                const auto& [blockNum, blockLogs] = *blocks[idx];

                                try
                                {
                                    // Write to all writers (Parquet/JSON and optionally ClickHouse)
                                    for (auto& writer : writers)
                                    {
                                        if (!writer->writeBlock(blockNum, blockLogs))
                                        {
                                            throw std::runtime_error("Failed to write block");
                                        }
                                    }
                                    ++blocksWritten;
                                }
                                catch (const std::exception& e)
                                {
                                    spdlog::error("Failed to write block {}: {}", blockNum, e.what());
                                    ++writeFailed;
                                }
                            }
                        });
                    }

                    // Wait for all writer threads to complete
                    for (auto& thread : writerThreads)
                    {
                        thread.join();
                    }

                    // Flush writers after each page to ensure data is written
                    for (auto& writer : writers)
                    {
                        writer->flush();
                    }

                    if (writeFailed > 0)
                    {
                        spdlog::warn("  ⚠ Failed to write {} blocks", writeFailed.load());
                    }
                    spdlog::info("  ✓ Successfully wrote {} blocks to files", blocksWritten.load());
                }

                // ClickHouse: the whole page in batches of insertBatchSize rows
                if (args.insertDecodedLogs && !decodedLogsByBlock.empty())
                {
                    progress.setStatus("Inserting");
                    std::vector<ethereum_decoder::DecodedLogRecord> batch;
                    batch.reserve(std::min(args.insertBatchSize, pageDecodedCount.load()));
                    auto flushBatch = [&]()
                    {
                        if (batch.empty()) return;
                        if (ethereum.insertDecodedLogs(batch))
                        {
                            totalInserted += batch.size();
                        }
                        else
                        {
                            totalInsertFailed += batch.size();
                            spdlog::error("⚠ ClickHouse insert failed for {} decoded logs", batch.size());
                        }
                        batch.clear();
                    };
                    for (auto& [blockNum, blockLogs] : decodedLogsByBlock)
                    {
                        for (auto& record : blockLogs)
                        {
                            batch.push_back(std::move(record));
                            if (batch.size() >= args.insertBatchSize) flushBatch();
                        }
                    }
                    flushBatch();
                    spdlog::info("  ✓ ClickHouse: {} decoded logs inserted so far", totalInserted.load());
                }

                size_t finalBlocksCount = 0;
                {
                    std::lock_guard<std::mutex> lock(processedBlocksMutex);
                    finalBlocksCount = processedBlocks.size();
                }
                progress.updateProgress(pageNumber, totalProcessedLogs.load(), totalDecodedLogs.load(),
                                        finalBlocksCount);

                float decodeRate = pageProcessedCount > 0
                                       ? (static_cast<float>(pageDecodedCount.load()) / pageProcessedCount.load() *
                                           100.0f)
                                       : 0.0f;
                spdlog::info("  ✓ Page {}: processed {} logs, decoded {} ({:.1f}% success rate)",
                             pageNumber, pageProcessedCount.load(), pageDecodedCount.load(), decodeRate);
            };

            const bool streamOk = ethereum.streamLogs(args.blockRange.start, args.blockRange.end, processPage);

            progress.setStatus("Streaming completed");
            size_t totalBlocksProcessed = 0;
            {
                std::lock_guard<std::mutex> lock(processedBlocksMutex);
                totalBlocksProcessed = processedBlocks.size();
            }
            progress.updateProgress(0, totalProcessedLogs.load(), totalDecodedLogs.load(), totalBlocksProcessed);
            progress.stop();

            spdlog::info("\n✓ Streaming completed: processed {} logs, successfully decoded {}",
                         totalProcessedLogs.load(),
                         totalDecodedLogs.load());

            spdlog::info("\nFlushing all writers...");
            for (auto& writer : writers)
            {
                writer->flush();
            }

            spdlog::info("\n✓ Writer Statistics:");
            for (const auto& writer : writers)
            {
                spdlog::info("  Written: {} records, Failed: {} records",
                             writer->getTotalWritten(),
                             writer->getTotalWritten() + writer->getPendingCount() - writer->getTotalWritten());
            }

            float totalDecodeRate = totalProcessedLogs > 0
                                        ? (static_cast<float>(totalDecodedLogs.load()) / totalProcessedLogs.load() *
                                            100.0f)
                                        : 0.0f;
            spdlog::info("\n✓ Streaming log processing completed successfully");
            spdlog::info("  Total processed: {} logs", totalProcessedLogs.load());
            spdlog::info("  Total decoded: {} logs ({:.1f}% success rate)", totalDecodedLogs.load(), totalDecodeRate);
            spdlog::info("  Total skipped: {} logs (no ABI or decode failure)",
                         totalProcessedLogs.load() - totalDecodedLogs.load());
            if (args.insertDecodedLogs)
            {
                spdlog::info("  ClickHouse insertion: {} inserted, {} failed", totalInserted.load(), totalInsertFailed.load());
            }
            else
            {
                spdlog::info("  ClickHouse insertion: disabled (use --insert-decoded-logs to enable)");
            }
            spdlog::info("  Output directory: {}", args.outputDir);

            // Machine-readable summary on stdout, and a failing exit code when work was lost,
            // so scripts can retry the block range
            std::cout << "\nprocessed=" << totalProcessedLogs.load() << " decoded=" << totalDecodedLogs.load()
                      << " inserted=" << totalInserted.load() << " insert_failed=" << totalInsertFailed.load()
                      << " stream_ok=" << (streamOk ? 1 : 0) << " abi_fetch_failed=" << abiFetchFailures.load() << std::endl;
            if (!streamOk || totalInsertFailed > 0 || abiFetchFailures > 0)
            {
                spdlog::error("Incomplete run: stream_ok={} insert_failed={} abi_fetch_failed={}", streamOk,
                              totalInsertFailed.load(), abiFetchFailures.load());
                spdlog::shutdown();
                return 2;
            }
        }
        catch (const std::exception& e)
        {
            spdlog::error("Error: {}", e.what());
            return 1;
        }

        spdlog::shutdown();
        return 0;
    }
} // namespace decode_clickhouse

int main(int argc, char* argv[])
{
    return decode_clickhouse::run(argc, argv);
}
