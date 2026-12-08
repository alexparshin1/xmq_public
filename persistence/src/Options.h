#pragma once

#include <cstdint>
#include <string>

namespace persistence_bench {

/// The storage engine under test. The broker's first SQL backend is one implementation over
/// three drivers, so the tool is one measurement over the same three.
enum class Backend
{
    Redis,
    PostgreSQL,
    SQLite3
};

struct Options
{
    Backend     backend {Backend::Redis};
    std::string uri;
    int64_t     records {1'000'000};
    int         batch {1000};
    int         threads {2};
    int         window {1000};
    int         sessions {320};
    int         payload {64};
    std::string table {"bench_message"};
    std::string sync {"default"};
    int64_t     prefill {0};
    int64_t     backlog {0};
    bool        keep {false};
    bool        verify {false};
};

/// Parses the command line; exits with usage() when an argument is missing or unknown.
Options parseOptions(int argc, char** argv);

/// The text printed for --help.
std::string usage();

/// Name of the backend as it is written in a report.
std::string backendName(Backend backend);

} // namespace persistence_bench
