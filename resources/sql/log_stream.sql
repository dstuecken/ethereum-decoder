-- Query for streaming logs, one page at a time
-- Parameters: {START_BLOCK}, {END_BLOCK}, {PAGE_SIZE}
--   Keyset pagination (fast at any depth): {FIRST_PAGE} is 1 on the first page and 0 after it;
--   {AFTER_BLOCK}/{AFTER_LOG_INDEX} are blockNumber/logIndex of the last row of the previous page.
--   Keep the plain `blockNumber >= {AFTER_BLOCK}` condition: it lets ClickHouse use the primary key.
--   (A query that uses {OFFSET} instead is paged with LIMIT/OFFSET, which gets slower page by page.)
-- Optional extra columns, read by name: blockTimestamp (or block_timestamp), txIndex (or tx_index)
SELECT transactionHash, blockNumber, address, data, logIndex,
       topic0, topic1, topic2, topic3
FROM logs
WHERE blockNumber >= {START_BLOCK} AND blockNumber <= {END_BLOCK}
  AND blockNumber >= {AFTER_BLOCK}
  AND ({FIRST_PAGE} OR blockNumber > {AFTER_BLOCK} OR logIndex > {AFTER_LOG_INDEX})
  AND removed = 0
ORDER BY blockNumber, logIndex
LIMIT {PAGE_SIZE}
