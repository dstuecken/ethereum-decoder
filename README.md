# EVM Event Log Decoder (C++)

A high-performance C++ library and toolset for decoding event logs from **any EVM-compatible chain**: Ethereum mainnet, L2s such as Arbitrum, Optimism and Base, sidechains such as Polygon, BNB Chain and Avalanche C-Chain, and testnets. Give it a contract ABI and the raw log (`topics` + `data`), and it returns the event name and typed, named arguments.

It works for any contract and any event, not only token standards like ERC-20 or ERC-721. Every EVM chain uses the same Solidity ABI encoding and the same Keccak-256 event signatures, so nothing is chain-specific. If you have the ABI, the event can be decoded (see the type limits below).

### What it decodes

- Any event defined in a contract's ABI JSON, matched by its `topic0` signature hash
- Indexed parameters (from topics) and non-indexed parameters (from data)
- Solidity ABI types: `address`, `bool`, `uint<N>`/`int<N>`, `bytes<N>`, dynamic `bytes` and `string`, and fixed or dynamic arrays of these
- Proxy contracts: in `decode_clickhouse`, logs emitted by a proxy are decoded with its implementation's ABI when `IMPLEMENTATION_ADDRESS` is set

- A log only matches an event when it has one topic per indexed parameter, so events that share a `topic0` but differ in indexing (ERC-20 and ERC-721 `Transfer`) are not confused

Not supported yet: tuple (struct) parameters make the whole event fail to decode (`decode_clickhouse` counts it as skipped).

### Components

This project provides a core decoding library and two applications:

- **`decode_log`**: decode a single log from the command line
- **`decode_clickhouse`**: bulk-decode logs for a block range stored in ClickHouse, in parallel

## Project Structure

This project consists of:

### 1. **ethereum_decoder** (Core Library)
- **Location**: `app/ethereum_decoder/`
- **Purpose**: Core library providing EVM log decoding functionality
- **Features**:
  - ABI parsing from JSON files
  - Event log decoding for the common Solidity ABI types
  - Keccak256 hashing for event signatures
- **Build Output**: `lib/libethereum_decoder.a`

### 2. **decode_log** (CLI Application)
- **Location**: `app/decode_log/`
- **Purpose**: Command-line tool for decoding individual EVM logs
- **Features**:
  - Decode single logs from command-line input
  - Support for human-readable and JSON output formats
  - Quick testing and debugging of log data or use within scripts
- **Build Output**: `bin/decode_log`

### 3. **decode_clickhouse** (Streaming Application)
- **Location**: `app/decode_clickhouse/`
- **Purpose**: High-performance streaming processor for bulk log decoding
- **Features**:
  - Stream logs for a block range directly from a ClickHouse database (any EVM chain's logs)
  - Fetch the matching contract ABIs from ClickHouse automatically
  - Parallel processing with configurable worker threads
  - Output to Parquet files (with Apache Arrow) or JSON
  - Optional direct insertion back to ClickHouse
  - Real-time progress tracking
  - Comprehensive logging with configurable verbosity
- **Build Output**: `bin/decode_clickhouse`

## Building the Project

### Prerequisites

- C++17 compatible compiler (GCC 7+, Clang 6+)
- Git (for fetching dependencies)
- (Optional) Apache Arrow for Parquet support. `install_dependencies.sh` builds it, or use a system install (`brew install apache-arrow`)
- (Optional) ClickHouse C++ client dependencies

### Quick Start

```bash
# 1. Clone the repository
git clone git@github.com:dstuecken/ethereum-decoder.git
cd ethereum-decoder

# 2. Install dependencies
./install_dependencies.sh

# 3. Build all components (library + both applications)
# Build individual components:
./make_ethereum_decoder_lib.sh    # Build core library
./make_decode_log.sh              # Build decode_log application
./make_decode_clickhouse.sh       # Build decode_clickhouse (Parquet enabled by default)
```

Or build everything at once with `make`.

### Individual Build Scripts

Build specific components:

```bash
# Build only the core library
./make_ethereum_decoder_lib.sh

# Build only decode_log application (auto-builds library if needed)
./make_decode_log.sh

# Build only decode_clickhouse application (auto-builds library if needed)
./make_decode_clickhouse.sh                    # With Parquet support (default)
DISABLE_PARQUET=1 ./make_decode_clickhouse.sh  # Without Parquet (JSON only)
```

### Build Output

After building, you'll find:
```
ethereum-decoder/
├── lib/
│   └── libethereum_decoder.a    # Core decoding library
├── bin/
│   ├── decode_log               # CLI decoder application
│   └── decode_clickhouse        # Streaming decoder application
└── decoded_logs/                # Default output directory (created at runtime)
```

## Using the Applications

### decode_log - CLI Log Decoder

Decode individual event logs from any EVM chain from the command line. Pass the ABI of the contract that emitted the log; `resources/abis/erc20.json` is only an example.

**Basic Usage:**
```bash
# Decode a single log
./bin/decode_log resources/abis/erc20.json --log-data "topics:data"

# Output as JSON
./bin/decode_log resources/abis/erc20.json --log-data "topics:data" --format json

# Show help
./bin/decode_log --help
```

**Example - Decoding an ERC20 Transfer Event:**
```bash
./bin/decode_log resources/abis/erc20.json --log-data \
  "0xddf252ad1be2c89b69c2b068fc378daa952ba7f163c4a11628f55a4df523b3ef,\
0x000000000000000000000000a9d1e08c7793af67e9d92fe308d5697fb81d3e43,\
0x00000000000000000000000077696bb39917c91a0c3908d577d5e322095425ca:\
0x00000000000000000000000000000000000000000000000000000000000003e8"
```

**Output Formats:**
- **human** (default): Human-readable format with detailed information
- **json**: Clean JSON output for programmatic use

### decode_clickhouse - Streaming Log Decoder

Process large volumes of logs from ClickHouse with parallel processing and batch output. The tool doesn't care which chain the logs come from: point it at a database containing logs from Ethereum, an L2 or any other EVM chain, together with the ABIs of the contracts you want decoded.

**Required tables:**

The built-in queries read from two tables in the database given with `--database`. Column names must match; types can be adjusted as noted.

```sql
-- Raw event logs (one row per log)
CREATE TABLE logs (
    transactionHash String,
    blockNumber     UInt64,            -- UInt32 / Int64 also accepted
    address         String,            -- emitting contract, lowercase 0x-hex
    data            String,
    logIndex        UInt64,            -- UInt32 / Int64 also accepted
    topic0          Nullable(String),
    topic1          Nullable(String),
    topic2          Nullable(String),
    topic3          Nullable(String),
    removed         UInt8
) ENGINE = MergeTree ORDER BY (blockNumber, logIndex);

-- Contract ABIs used for decoding
CREATE TABLE decoded_contracts (
    ADDRESS                String,     -- contract address, lowercase 0x-hex
    NAME                   String,
    ABI                    String,     -- ABI JSON array
    IMPLEMENTATION_ADDRESS String      -- for proxies: address the ABI belongs to, else ''
) ENGINE = MergeTree ORDER BY ADDRESS;
```

Logs whose contract has no ABI in `decoded_contracts` are skipped and counted in the summary. With `--insert-decoded-logs`, results are written to a `decoded_logs` table (`transactionHash`, `logIndex`, `contractAddress`, `eventName`, `eventSignature`, `signature`, `args`). Queries can be customised; see [Query Configuration](resources/docs/QUERY_CONFIG_USAGE.md).

**Writing to your own table:** `decoded_logs` in `config.json` (in the `--sql-config-dir`) names the target table and maps its columns to record fields. Inserts are native-protocol block inserts (one per `--insert-batch-size` rows); `"insert_mode": "template"` brings back the old one-INSERT-per-log template from `decoded_logs_insert.sql`.

```json
{
  "decoded_logs": {
    "table": "mydb.logs_decoded",
    "columns": {
      "block_timestamp": "blockTimestamp", "block_number": "blockNumber", "tx_hash": "transactionHash",
      "tx_index": "txIndex", "log_index": "logIndex", "contract_address": "contractAddress",
      "topic0": "topic0", "topic1": "topic1", "topic2": "topic2", "topic3": "topic3", "data": "data",
      "event_name": "eventName", "signature": "signature", "decoded_data": "args",
      "abi_source": "abiName", "inserted_at": "insertedAt"
    }
  }
}
```

Fields: `transactionHash`, `blockNumber`, `logIndex`, `contractAddress`, `eventName`, `eventSignature` (topic0 hash), `signature` (`Transfer(address,address,uint256)`), `args`, `topic0`..`topic3` (Nullable), `data`, `abiName` (`NAME` of the ABI row), `insertedAt` (DateTime64(3)), and, when the log query returns columns named `blockTimestamp`/`block_timestamp` and `txIndex`/`tx_index`, `blockTimestamp` (DateTime) and `txIndex`. ClickHouse converts compatible types on insert (for example into `UInt32` or `LowCardinality(String)` columns).

**Paging:** the log query is paged by the last `(blockNumber, logIndex)` it returned (`{FIRST_PAGE}`, `{AFTER_BLOCK}`, `{AFTER_LOG_INDEX}` in `log_stream.sql`), so every page is a primary-key range read no matter how deep into the range it is. A custom query that still uses `{OFFSET}` keeps working with LIMIT/OFFSET paging. The next page is fetched while the current one is decoded, and parsed ABIs are cached for the whole run.

**Basic Usage:**
```bash
# Decode logs from ClickHouse and save to Parquet files
./bin/decode_clickhouse \
  --host clickhouse.example.com \
  --user myuser \
  --password mypass \
  --database ethereum \
  --blockrange 18000000-18001000 \
  --output-dir decoded_logs

# With all options (local server on the native port)
./bin/decode_clickhouse \
  --host localhost \
  --user default \
  --password mypass \
  --database ethereum \
  --port 9000 \
  --blockrange 1000-5000 \
  --workers 8 \
  --logs-page-size 50000 \
  --output-dir results \
  --json \
  --log-level debug \
  --log-file decode.log

# Insert decoded logs back to ClickHouse into decoded_logs table
./bin/decode_clickhouse \
  --host localhost \
  --user default \
  --password mypass \
  --database ethereum \
  --blockrange 100000-500000 \
  --workers 16 \
  --insert-decoded-logs

# Bulk backfill: ClickHouse only, compact args, large pages
./bin/decode_clickhouse \
  --host localhost --port 9000 --user default --password '' \
  --database ethereum \
  --blockrange 18000000-19000000 \
  --workers 8 --logs-page-size 200000 \
  --insert-decoded-logs --no-files --args-format compact --only-abi-events \
  --sql-config-dir my_sql_config/
```

The last line of stdout is a machine-readable summary (`processed=… decoded=… inserted=… insert_failed=… stream_ok=…`); the exit code is 2 when fetching stopped early or an insert failed, so scripts can retry the block range.

**Command-Line Options:**

**Required:**
- `--host <hostname>`: ClickHouse server hostname
- `--user <username>`: ClickHouse username
- `--password <password>`: ClickHouse password (`''` for none)
- `--database <database>`: ClickHouse database name
- `--blockrange <start-end>`: Block range to process (e.g., 1000-2000)

**Optional:**
- `--port <port>`: ClickHouse native-protocol port (default: 8443). Use 9440 for ClickHouse Cloud, 9000 for a local server. TLS is enabled automatically for `*.clickhouse.cloud` hosts
- `--workers <count>`: Number of parallel workers (default: 8)
- `--logs-page-size <size>`: Number of logs fetched per query page (default: 25000)
- `--insert-decoded-logs`: Insert decoded logs back to ClickHouse
- `--output-dir <dir>`: Output directory for files (default: decoded_logs)
- `--json`: Force JSON output instead of Parquet
- `--log-level <level>`: Logging verbosity: debug, info, warning, error (default: info)
- `--log-file <path>`: Log file path (default: decode_clickhouse.log)
- `--sql-config-dir <dir>`: Directory with custom SQL queries and `config.json`
- `--timeout <seconds>`: Socket send/receive timeout (default: 300; was a fixed 30, which a busy server can exceed while acknowledging a large insert)
- `--no-files`: Do not write the per-block Parquet/JSON files (e.g. with `--insert-decoded-logs`)
- `--args-format <full|compact>`: `full` (default) is the JSON document with event, typed parameters and raw log; `compact` is `{"param": value}` with integers up to 2^53-1 as numbers and larger ones as strings (about 4x faster to produce, 5x smaller)
- `--insert-batch-size <n>`: Rows per ClickHouse insert (default: 100000)
- `--only-abi-events`: Keep only logs matched to an event in the contract's ABI; drops the built-in `Transfer`/`Approval` fallback and `UnknownEvent` rows

**Output Formats:**
- **Parquet** (default if Apache Arrow available): One `.parquet` file per block
- **JSON** (fallback or with --json flag): One `.json` file per block

**Progress Display:**
The application shows real-time progress:
```
⠋ Decoding │ Blocks: 234/1000 │ Page: 15 │ Logs: 12,345 │ Decoded: 10,234 (83.0%) │ Workers: 4 │ Time: 2m 15s
```

## Library Integration

The core library is chain-agnostic and can be linked into your own C++ projects: build `lib/libethereum_decoder.a` and include the headers in `app/ethereum_decoder/include/`. See `app/decode_log/` for a minimal example of loading an ABI and decoding a log.

## Dependencies

The project uses the following dependencies (automatically installed by `install_dependencies.sh`):

- **spdlog**: Fast C++ logging library
- **nlohmann/json**: JSON parsing and serialization
- **ClickHouse C++ client**: For database connectivity
- **Apache Arrow** (on by default, can be disabled): For Parquet file support
- **Abseil**: Required by ClickHouse client

## Performance

Measured on an Apple Silicon laptop (`./make_bench_decode.sh`, one thread, mix of ERC-20 `Transfer`, Uniswap V3 `Swap` and an event with `string` and `uint256[]`):

| | before | after |
|---|---:|---:|
| decode | 82k logs/s | 520k logs/s |
| decode + full JSON | 48k logs/s | 96k logs/s |
| decode + compact JSON | – | 400k logs/s |

`decode_clickhouse` end to end (`--workers 8 --logs-page-size 500000 --insert-decoded-logs --no-files`), 6.8M real logs of which 4.3M decoded, local ClickHouse with the logs held in memory so the source read is not the bottleneck:

| | before | after |
|---|---:|---:|
| `--args-format compact` | – | ≈530k logs/s (12.9 s) |
| `--args-format full` | ≈3.3k logs/s | ≈370k logs/s (18.5 s) |

Before, every decoded log was a separate `INSERT` statement and LIMIT/OFFSET paging got slower with every page. On disk-backed tables the run is bound by how fast ClickHouse reads the logs; decoding and inserting stay at the rates above.

## Testing

Test the applications:
```bash
# Test the library by building decode_log
./make_decode_log.sh

# Test decode_log with ERC20 transfer example
./bin/decode_log resources/abis/erc20.json --log-data \
  "0xddf252ad1be2c89b69c2b068fc378daa952ba7f163c4a11628f55a4df523b3ef,0x000000000000000000000000a9d1e08c7793af67e9d92fe308d5697fb81d3e43,0x00000000000000000000000077696bb39917c91a0c3908d577d5e322095425ca:0x00000000000000000000000000000000000000000000000000000000000003e8"

# Test decode_clickhouse (requires ClickHouse connection)
./bin/decode_clickhouse --help
```

## Troubleshooting

### Missing ABIs
If decode_clickhouse reports "No ABI found for contract", ensure:
1. ABIs are loaded into the `decoded_contracts` table
2. Addresses in `logs.address` and `decoded_contracts.ADDRESS` use the same format (lowercase `0x`-hex)
3. For proxy contracts, the implementation's ABI is stored with `IMPLEMENTATION_ADDRESS` set

### Parquet Support
If Parquet files aren't being created:
1. Make sure Arrow was built by `./install_dependencies.sh` (or install it system-wide: `brew install apache-arrow`)
2. Rebuild with: `./make_decode_clickhouse.sh` and check that it reports Arrow/Parquet libraries were found
3. Or use `--json` flag to force JSON output

### OpenSSL Issues
If you encounter OpenSSL errors during `clickhouse-cpp` build:
```bash
# Ensure OpenSSL is installed
brew install openssl

# Clean and rebuild if needed
./clean.sh --deps
./install_dependencies.sh
```

### Build Issues
If dependencies fail to build:
1. Ensure you have a C++17 compatible compiler (GCC 7+, Clang 6+)
2. Run `./install_dependencies.sh` to fetch all dependencies
3. Check `deps/` directory for successful builds
4. Try building components individually:
   - `./make_ethereum_decoder_lib.sh` (core library)
   - `./make_decode_log.sh` (CLI application)
   - `./make_decode_clickhouse.sh` (streaming application)

### Cleaning Build Files
```bash
# Clean build artifacts only (keep dependencies)
./clean.sh
# or: make clean

# Clean everything including dependencies
./clean.sh --deps

# Clean only dependencies (keep build files)
./clean.sh --deps-only
# or: make clean-deps
```

## License

MIT License