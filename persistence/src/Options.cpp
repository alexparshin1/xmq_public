#include "Options.h"

#include <cstdlib>
#include <iostream>
#include <stdexcept>

namespace persistence_bench {

namespace {

[[noreturn]] void fail(const std::string& message)
{
    std::cerr << "persistence_bench: " << message << "\n\n" << usage();
    std::exit(2);
}

int64_t integer(const std::string& name, const std::string& text)
{
    try
    {
        size_t consumed = 0;
        const auto value = std::stoll(text, &consumed);
        if (consumed != text.size())
            fail(name + " is not a number: " + text);
        return value;
    }
    catch (const std::exception&)
    {
        fail(name + " is not a number: " + text);
    }
}

} // namespace

std::string backendName(const Backend backend)
{
    switch (backend)
    {
        case Backend::Redis:
            return "redis";
        case Backend::PostgreSQL:
            return "postgresql";
        case Backend::SQLite3:
            return "sqlite3";
    }
    return "unknown";
}

Options parseOptions(const int argc, char** argv)
{
    Options options;

    for (int i = 1; i < argc; ++i)
    {
        const std::string argument = argv[i];
        const auto value = [&](const std::string& name) -> std::string {
            if (i + 1 >= argc)
                fail(name + " needs a value");
            return argv[++i];
        };

        if (argument == "--help" || argument == "-h")
        {
            std::cout << usage();
            std::exit(0);
        }
        else if (argument == "--backend")
        {
            const auto name = value(argument);
            if (name == "redis")
                options.backend = Backend::Redis;
            else if (name == "postgresql" || name == "postgres" || name == "pg")
                options.backend = Backend::PostgreSQL;
            else if (name == "sqlite3" || name == "sqlite")
                options.backend = Backend::SQLite3;
            else
                fail("unknown backend: " + name);
        }
        else if (argument == "--uri")
            options.uri = value(argument);
        else if (argument == "--records")
            options.records = integer(argument, value(argument));
        else if (argument == "--batch")
            options.batch = static_cast<int>(integer(argument, value(argument)));
        else if (argument == "--threads")
            options.threads = static_cast<int>(integer(argument, value(argument)));
        else if (argument == "--window")
            options.window = static_cast<int>(integer(argument, value(argument)));
        else if (argument == "--sessions")
            options.sessions = static_cast<int>(integer(argument, value(argument)));
        else if (argument == "--payload")
            options.payload = static_cast<int>(integer(argument, value(argument)));
        else if (argument == "--table")
            options.table = value(argument);
        else if (argument == "--sync")
            options.sync = value(argument);
        else if (argument == "--prefill")
            options.prefill = integer(argument, value(argument));
        else if (argument == "--backlog")
            options.backlog = integer(argument, value(argument));
        else if (argument == "--keep")
            options.keep = true;
        else if (argument == "--verify")
            options.verify = true;
        else
            fail("unknown argument: " + argument);
    }

    if (options.uri.empty())
        fail("--uri is required");
    if (options.records <= 0)
        fail("--records must be above zero");
    if (options.batch <= 0)
        fail("--batch must be above zero");
    if (options.threads <= 0)
        fail("--threads must be above zero");
    if (options.sessions <= 0)
        fail("--sessions must be above zero");
    if (options.payload < 16)
        fail("--payload must be at least 16 bytes: the record header takes 16");
    if (options.window <= 0)
        options.window = options.batch;
    return options;
}

std::string usage()
{
    return
        "Usage: persistence_bench --uri URI [options]\n"
        "\n"
        "Writes records in the shape the broker stores them - a key, a sequence number and a packed\n"
        "record - and reports how many per second the storage engine takes. One batch is one commit:\n"
        "one pipelined group of HSETs per session on Redis, one multi-row INSERT on SQL.\n"
        "\n"
        "  --backend NAME     redis (default), postgresql, sqlite3\n"
        "  --uri URI          redis://host:port/db, postgresql://user:pass@host/db,\n"
        "                     sqlite3://localhost//absolute/path.db\n"
        "  --records N        Total records to write (default 1000000).\n"
        "  --batch N          Records per commit (default 1000).\n"
        "  --threads N        Writer threads, each with its own connection (default 2).\n"
        "  --window N         Redis only: records allowed in flight before a writer waits\n"
        "                     (default: one batch). This is the broker's max_queued_writes.\n"
        "  --sessions N       Distinct sessions (hashes / session_id values) the records are\n"
        "                     spread over (default 320).\n"
        "  --payload N        Record size in bytes, header included (default 64).\n"
        "  --table NAME       SQL table (default bench_message).\n"
        "  --sync MODE        Durability per commit: default (leave the engine as configured), off,\n"
        "                     normal, on, remote. SQLite maps these to PRAGMA synchronous OFF/NORMAL/\n"
        "                     FULL and enables WAL; PostgreSQL to synchronous_commit off/local/on/\n"
        "                     remote_apply. 'on' is the honest comparison with the broker's Durable\n"
        "                     mode; 'off' measures the pipeline, not the disk.\n"
        "  --prefill N        SQL only: write N rows before timing anything, so the measurement\n"
        "                     starts on a table that already has rows and a live index.\n"
        "  --backlog N        SQL only: after each batch, delete the oldest rows until a thread\n"
        "                     holds no more than N. This is the acknowledgement path, and it is\n"
        "                     metered separately. 0 keeps everything.\n"
        "  --keep             Leave the written records in place.\n"
        "  --verify           Count the records back after the run.\n"
        "\n"
        "Exit status is 0 only when every record was written and, with --verify, counted back.\n";
}

} // namespace persistence_bench
