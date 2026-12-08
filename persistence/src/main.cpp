#include "Options.h"
#include "RedisWriter.h"
#include "SqlWriter.h"
#include "Writer.h"

#include <sptk5/db/DatabaseConnectionPool.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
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

double percentile(const std::vector<double>& values, const double fraction)
{
    if (values.empty())
        return 0;
    std::vector<double> sorted(values);
    std::sort(sorted.begin(), sorted.end());
    const auto index = static_cast<size_t>(fraction * static_cast<double>(sorted.size() - 1));
    return sorted[index];
}

struct Result
{
    std::vector<double> batchMs;
    std::vector<double> deleteMs;
    int64_t             written {0};
    int64_t             deleted {0};
};

std::unique_ptr<Writer> makeWriter(const Options& options,
                                  const std::shared_ptr<sptk::DatabaseConnectionPool>& pool,
                                  std::atomic<int64_t>* nextId)
{
    if (options.backend == Backend::Redis)
        return std::make_unique<RedisWriter>(options.uri, options.window, options.sessions);
    return std::make_unique<SqlWriter>(pool, options.backend, options.table, options.batch, options.sync,
                                       nextId);
}

/// Fills the table with rows that are already there when the measurement starts: an insert into
/// an empty table is not an insert into a table a broker has been writing into for an hour.
void prefill(const Options& options, const std::shared_ptr<sptk::DatabaseConnectionPool>& pool, Writer& writer)
{
    const auto started = Clock::now();
    int64_t    written = 0;
    while (written < options.prefill)
    {
        const auto count = std::min<int64_t>(options.batch, options.prefill - written);
        std::vector<Record> records;
        records.reserve(static_cast<size_t>(count));
        for (int64_t index = written; index < written + count; ++index)
            records.push_back(makeRecord(index % options.sessions, index / options.sessions, options.payload));
        writer.writeBatch(records);
        written += count;
    }
    const auto elapsed = std::chrono::duration<double>(Clock::now() - started).count();
    std::cout << "  prefill   " << thousands(options.prefill) << " rows in " << std::fixed
              << std::setprecision(2) << elapsed << " s ("
              << thousands(static_cast<int64_t>(static_cast<double>(options.prefill) / elapsed))
              << " rows/s)\n";
}

/// One writer thread: takes batches of the record range until it is exhausted, and times each
/// write. A batch is written by the thread that built it, so the batch latency is that writer's
/// round trip and commit, not an average across threads.
void runWriter(Writer& writer, const Options& options, std::atomic<int64_t>& nextIndex,
               Result& result, std::exception_ptr& failure, std::mutex& failureMutex)
{
    try
    {
        // Rows this thread still holds, oldest first: with --backlog the thread deletes the
        // oldest as it goes, which is the broker acknowledging messages it published a while ago.
        std::deque<int64_t> held;
        const auto keep = options.backlog > 0 ? std::max<int64_t>(options.backlog / options.threads, options.batch) : 0;

        while (true)
        {
            const auto start = nextIndex.fetch_add(options.batch);
            if (start >= options.records)
                break;

            const auto count = std::min<int64_t>(options.batch, options.records - start);
            std::vector<Record> records;
            records.reserve(static_cast<size_t>(count));
            for (int64_t index = start; index < start + count; ++index)
                records.push_back(makeRecord(index % options.sessions, index / options.sessions, options.payload));

            std::vector<int64_t> ids;
            const auto before = Clock::now();
            writer.writeBatch(records, keep > 0 ? &ids : nullptr);
            const auto after = Clock::now();

            result.batchMs.push_back(std::chrono::duration<double, std::milli>(after - before).count());
            result.written += count;

            if (keep > 0)
            {
                held.insert(held.end(), ids.begin(), ids.end());
                if (static_cast<int64_t>(held.size()) > keep)
                {
                    const auto expire = static_cast<size_t>(held.size() - keep);
                    std::vector<int64_t> expired(held.begin(), held.begin() + static_cast<std::ptrdiff_t>(expire));
                    held.erase(held.begin(), held.begin() + static_cast<std::ptrdiff_t>(expire));

                    const auto deleteBefore = Clock::now();
                    writer.deleteBatch(expired);
                    const auto deleteAfter = Clock::now();

                    result.deleteMs.push_back(
                        std::chrono::duration<double, std::milli>(deleteAfter - deleteBefore).count());
                    result.deleted += static_cast<int64_t>(expired.size());
                }
            }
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

    const bool sql = options.backend != Backend::Redis;
    if (!sql && (options.prefill > 0 || options.backlog > 0))
    {
        std::cerr << "persistence_bench: --prefill and --backlog are SQL only; Redis deletes a hash "
                     "field, not a row\n";
        return 2;
    }

    std::shared_ptr<sptk::DatabaseConnectionPool> pool;
    std::atomic<int64_t>                          nextId {0};
    const std::string                             table = options.table;
    if (sql)
    {
        pool = std::make_shared<sptk::DatabaseConnectionPool>(sptk::String(options.uri),
                                                              static_cast<unsigned>(options.threads));
        // A run measures a storage that starts empty, and --verify counts what this run wrote:
        // with --keep the table is kept as it is and the rows are added to it.
        SqlWriter::createTable(pool, options.backend, table, !options.keep);
        nextId = SqlWriter::maxId(pool, table);
    }
    else if (!options.keep)
    {
        // The Redis keys are known by name, so the clean start deletes exactly them and never
        // touches another node's state in the same database.
        RedisWriter cleaner(options.uri, options.window, options.sessions);
        cleaner.erase();
    }

    std::string writerDescription;
    {
        const auto probe = makeWriter(options, pool, &nextId);
        writerDescription = probe->describe();
    }

    std::cout << "=== persistence_bench ===\n";
    std::cout << "  backend   " << maskedUri(options.uri) << "\n";
    std::cout << "  writer    " << writerDescription << "\n";
    std::cout << "  threads   " << options.threads << ", batch " << options.batch
              << ", sessions " << options.sessions << ", payload " << options.payload << " B\n";
    if (options.prefill > 0)
    {
        auto filler = makeWriter(options, pool, &nextId);
        prefill(options, pool, *filler);
        filler->finish();
    }

    std::atomic<int64_t> nextIndex {0};
    std::vector<Result>  results(static_cast<size_t>(options.threads));
    std::exception_ptr   failure;
    std::mutex           failureMutex;

    const auto started = Clock::now();

    std::vector<std::thread> threads;
    threads.reserve(static_cast<size_t>(options.threads));
    for (int index = 0; index < options.threads; ++index)
    {
        threads.emplace_back([&, index] {
            auto writer = makeWriter(options, pool, &nextId);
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

    int64_t             written = 0;
    int64_t             deleted = 0;
    std::vector<double> batchMs;
    std::vector<double> deleteMs;
    for (const auto& result: results)
    {
        written += result.written;
        deleted += result.deleted;
        batchMs.insert(batchMs.end(), result.batchMs.begin(), result.batchMs.end());
        deleteMs.insert(deleteMs.end(), result.deleteMs.begin(), result.deleteMs.end());
    }

    std::cout << "  records   " << thousands(written) << "\n";
    std::cout << "  elapsed   " << std::fixed << std::setprecision(3) << elapsed << " s\n";
    std::cout << "  rate      " << thousands(static_cast<int64_t>(static_cast<double>(written) / elapsed))
              << " records/s\n";
    std::cout << "  batch     p50 " << std::setprecision(2) << percentile(batchMs, 0.50) << " ms"
              << ", p95 " << percentile(batchMs, 0.95) << " ms"
              << ", p99 " << percentile(batchMs, 0.99) << " ms"
              << ", max " << percentile(batchMs, 1.0) << " ms\n";
    if (deleted > 0)
    {
        std::cout << "  deletes   " << thousands(deleted) << " rows, p50 " << percentile(deleteMs, 0.50)
                  << " ms, p99 " << percentile(deleteMs, 0.99) << " ms\n";
        std::cout << "  retained  " << thousands(written - deleted) << " rows\n";
    }

    const auto expected = options.prefill + written - deleted;
    int64_t    counted = -1;
    if (options.verify)
    {
        auto verifier = makeWriter(options, pool, &nextId);
        counted = verifier->verify();
        std::cout << "  verify    " << thousands(counted) << " rows counted back\n";
    }

    if (!options.keep)
    {
        if (sql)
            SqlWriter::dropTable(pool, table);
        else
        {
            auto cleaner = makeWriter(options, pool, &nextId);
            cleaner->erase();
        }
    }

    const bool complete = written == options.records;
    const bool verified = !options.verify || counted == expected;
    if (!complete)
        std::cerr << "persistence_bench: wrote " << written << " of " << options.records << " records\n";
    if (!verified)
        std::cerr << "persistence_bench: counted back " << counted << " of " << expected << " records\n";
    return complete && verified ? 0 : 1;
}

} // namespace persistence_bench

int main(int argc, char** argv)
{
    return persistence_bench::run(argc, argv);
}
