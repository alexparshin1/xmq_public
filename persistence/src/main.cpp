#include "Options.h"
#include "RedisWriter.h"
#include "SqlWriter.h"
#include "Writer.h"

#include <sptk5/db/DatabaseConnectionPool.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <numeric>
#include <stdexcept>
#include <thread>
#include <vector>

namespace persistence_bench {

namespace {

using Clock = std::chrono::steady_clock;

/// The URI with its credentials removed: a report is a file people paste, and the password in a
/// connection string is not part of what was measured.
std::string maskedUri(const std::string& uri)
{
    const auto scheme = uri.find("://");
    if (scheme == std::string::npos)
        return uri;
    const auto at = uri.find('@', scheme + 3);
    if (at == std::string::npos)
        return uri;
    const auto colon = uri.find(':', scheme + 3);
    if (colon == std::string::npos || colon > at)
        return uri;
    return uri.substr(0, scheme + 3) + "*****" + uri.substr(at);
}

std::string thousands(const int64_t value)
{
    std::string text = std::to_string(value);
    for (int position = static_cast<int>(text.size()) - 3; position > 0; position -= 3)
        text.insert(static_cast<size_t>(position), " ");
    return text;
}

double percentile(std::vector<double> values, const double fraction)
{
    if (values.empty())
        return 0;
    std::sort(values.begin(), values.end());
    const auto index = static_cast<size_t>(fraction * static_cast<double>(values.size() - 1));
    return values[index];
}

struct Result
{
    std::vector<double> batchMs;
    int64_t             written {0};
};

/// One writer thread: takes batches of the record range until it is exhausted, and times each
/// write. A batch is written by the thread that built it, so the batch latency is that writer's
/// round trip and commit, not an average across threads.
void runWriter(Writer& writer, const Options& options, std::atomic<int64_t>& nextIndex,
               Result& result, std::exception_ptr& failure, std::mutex& failureMutex)
{
    try
    {
        while (true)
        {
            const auto start = nextIndex.fetch_add(options.batch);
            if (start >= options.records)
                break;

            const auto count = std::min<int64_t>(options.batch, options.records - start);
            std::vector<Record> records;
            records.reserve(static_cast<size_t>(count));
            for (int64_t index = start; index < start + count; ++index)
            {
                const auto session = index % options.sessions;
                const auto sequence = index / options.sessions;
                records.push_back(makeRecord(session, sequence, options.payload));
            }

            const auto before = Clock::now();
            writer.writeBatch(records);
            const auto after = Clock::now();

            result.batchMs.push_back(std::chrono::duration<double, std::milli>(after - before).count());
            result.written += count;
        }
    }
    catch (...)
    {
        std::lock_guard lock(failureMutex);
        if (!failure)
            failure = std::current_exception();
        nextIndex = options.records;
    }
}

} // namespace

Record makeRecord(const int64_t session, const int64_t sequence, const int payloadSize)
{
    Record record;
    record.session = session;
    record.sequence = sequence;
    record.data.resize(static_cast<size_t>(payloadSize));
    std::memcpy(record.data.data(), &session, sizeof(session));
    std::memcpy(record.data.data() + sizeof(session), &sequence, sizeof(sequence));
    std::fill(record.data.begin() + static_cast<std::ptrdiff_t>(2 * sizeof(int64_t)), record.data.end(), 'x');
    return record;
}

int run(int argc, char** argv)
{
    const auto options = parseOptions(argc, argv);

    std::shared_ptr<sptk::DatabaseConnectionPool> pool;
    std::string                                   table = options.table;
    if (options.backend == Backend::SQLite3 || options.backend == Backend::PostgreSQL)
    {
        pool = std::make_shared<sptk::DatabaseConnectionPool>(sptk::String(options.uri),
                                                              static_cast<unsigned>(options.threads));
        SqlWriter::createTable(pool, options.backend, table);
        if (!options.keep)
        {
            // A run measures a storage that starts empty, and --verify counts what this run wrote.
            SqlWriter cleaner(pool, options.backend, table, options.batch, options.sync);
            cleaner.erase();
        }
    }
    else if (!options.keep)
    {
        // The Redis keys are known by name, so the clean start deletes exactly them and never
        // touches another node's state in the same database.
        RedisWriter cleaner(options.uri, options.window, options.sessions);
        cleaner.erase();
    }

    std::atomic<int64_t> nextIndex {0};
    std::vector<Result>  results(static_cast<size_t>(options.threads));
    std::exception_ptr   failure;
    std::mutex           failureMutex;
    std::string          writerDescription;

    const auto started = Clock::now();

    std::vector<std::thread> threads;
    threads.reserve(static_cast<size_t>(options.threads));
    for (int index = 0; index < options.threads; ++index)
    {
        threads.emplace_back([&, index] {
            std::unique_ptr<Writer> writer;
            if (options.backend == Backend::Redis)
                writer = std::make_unique<RedisWriter>(options.uri, options.window, options.sessions);
            else
                writer = std::make_unique<SqlWriter>(pool, options.backend, table, options.batch, options.sync);

            if (index == 0)
                writerDescription = writer->describe();

            runWriter(*writer, options, nextIndex, results[static_cast<size_t>(index)], failure, failureMutex);
            writer->finish();
        });
    }
    for (auto& thread: threads)
        thread.join();

    const auto elapsed = std::chrono::duration<double>(Clock::now() - started).count();

    if (failure)
    {
        try
        {
            std::rethrow_exception(failure);
        }
        catch (const std::exception& error)
        {
            std::cerr << "persistence_bench: write failed: " << error.what() << "\n";
        }
        return 1;
    }

    int64_t written = 0;
    std::vector<double> batchMs;
    for (const auto& result: results)
    {
        written += result.written;
        batchMs.insert(batchMs.end(), result.batchMs.begin(), result.batchMs.end());
    }

    std::cout << "=== persistence_bench ===\n";
    std::cout << "  backend   " << maskedUri(options.uri) << "\n";
    std::cout << "  writer    " << writerDescription << "\n";
    std::cout << "  threads   " << options.threads << ", batch " << options.batch
              << ", sessions " << options.sessions << ", payload " << options.payload << " B\n";
    std::cout << "  records   " << thousands(written) << "\n";
    std::cout << "  elapsed   " << std::fixed << std::setprecision(3) << elapsed << " s\n";
    std::cout << "  rate      " << thousands(static_cast<int64_t>(static_cast<double>(written) / elapsed))
              << " records/s\n";
    std::cout << "  batch     p50 " << std::setprecision(2) << percentile(batchMs, 0.50) << " ms"
              << ", p95 " << percentile(batchMs, 0.95) << " ms"
              << ", p99 " << percentile(batchMs, 0.99) << " ms"
              << ", max " << (batchMs.empty() ? 0.0 : *std::max_element(batchMs.begin(), batchMs.end()))
              << " ms\n";

    int64_t counted = -1;
    if (options.verify)
    {
        if (options.backend == Backend::Redis)
        {
            RedisWriter verifier(options.uri, options.window, options.sessions);
            counted = verifier.verify();
        }
        else
        {
            SqlWriter verifier(pool, options.backend, table, options.batch, options.sync);
            counted = verifier.verify();
        }
        std::cout << "  verify    " << thousands(counted) << " records counted back\n";
    }

    if (!options.keep)
    {
        if (options.backend == Backend::Redis)
        {
            RedisWriter cleaner(options.uri, options.window, options.sessions);
            cleaner.erase();
        }
        else
        {
            SqlWriter cleaner(pool, options.backend, table, options.batch, options.sync);
            cleaner.erase();
        }
    }

    const bool complete = written == options.records;
    const bool verified = !options.verify || counted == options.records;
    if (!complete)
        std::cerr << "persistence_bench: wrote " << written << " of " << options.records << " records\n";
    if (!verified)
        std::cerr << "persistence_bench: counted back " << counted << " of " << options.records << " records\n";
    return complete && verified ? 0 : 1;
}

} // namespace persistence_bench

int main(int argc, char** argv)
{
    return persistence_bench::run(argc, argv);
}
