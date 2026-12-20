#include "lib/protocol_trace.h"

#ifdef ENABLE_PROTOCOL_TRACE

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <limits>
#include <unordered_set>
#include <vector>
#include <unistd.h>

namespace protocol_trace {
namespace {

struct Row {
    uint64_t ns;
    uint64_t id;
    uint64_t a;
    uint64_t b;
    uint64_t c;
    const std::string *key;
    Event event;
};

std::string path;
std::vector<Row> rows;
std::unordered_set<std::string> keys;
std::size_t limit;
uint64_t sampleEvery;
uint64_t dropped;
int shard;
int replica;

constexpr const char *eventNames[] = {
    "bench_phase", "iocl_client_send", "iocl_client_reply",
    "iocl_ingress", "iocl_arrive", "iocl_persist", "iocl_first_acks",
    "iocl_early_first_ack", "iocl_poq_enter",
    "iocl_ready", "iocl_ordered", "iocl_can_ack", "iocl_final_send", "iocl_final_send_late",
    "iocl_final_acks", "iocl_replicated", "iocl_execute",
    "spanner_touch", "spanner_begin", "spanner_attempt", "spanner_retry_wait",
    "spanner_retry_start", "spanner_finish", "spanner_lock_wait",
    "spanner_get_wait",
    "spanner_get_resume", "spanner_get_abort", "spanner_prepare_wait",
    "spanner_prepare_recheck", "spanner_prepare_acquired", "spanner_abort", "spanner_commit",
};
static_assert(sizeof(eventNames) / sizeof(*eventNames) ==
              static_cast<unsigned>(Event::SPANNER_COMMIT) + 1, "Missing event name");

std::size_t ReadPositive(const char *name, std::size_t fallback)
{
    const char *value = std::getenv(name);
    if (!value) {
        return fallback;
    }
    char *end = nullptr;
    errno = 0;
    unsigned long long parsed = std::strtoull(value, &end, 10);
    if (*value < '0' || *value > '9' || *end || errno || parsed == 0 ||
        parsed > std::numeric_limits<std::size_t>::max()) {
        std::cerr << name << " must be a positive integer\n";
        std::exit(EXIT_FAILURE);
    }
    return static_cast<std::size_t>(parsed);
}

} // namespace

void Init(const std::string &process, int group, int index)
{
    const char *prefix = std::getenv("IOCL_TRACE_PREFIX");
    if (!prefix || !*prefix) {
        return;
    }
    shard = group;
    replica = index;
    sampleEvery = ReadPositive("IOCL_TRACE_SAMPLE_EVERY", 1);
    limit = ReadPositive("IOCL_TRACE_MAX_EVENTS", 1000000);
    rows.reserve(limit);
    char host[256] = {};
    gethostname(host, sizeof(host) - 1);
    path = std::string(prefix) + "." + host + "." + process + "." + std::to_string(getpid()) + ".csv";
    std::cerr << "Protocol trace will write to " << path << '\n';
}

bool Enabled()
{
    return !path.empty();
}

bool Selected(uint64_t id)
{
    if (!Enabled()) {
        return false;
    }
    if (sampleEvery == 1) {
        return true;
    }
    // Mix sequential IDs before taking the sample to avoid aliasing with key selection.
    id ^= id >> 33;
    id *= 0xff51afd7ed558ccdULL;
    id ^= id >> 33;
    id *= 0xc4ceb9fe1a85ec53ULL;
    id ^= id >> 33;
    return id % sampleEvery == 0;
}

void Record(uint64_t id, Event event, uint64_t a, uint64_t b, uint64_t c,
            const std::string *key)
{
    if (rows.size() == limit) {
        ++dropped;
        return;
    }
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    // Interned strings are stable across rehashes. Keep one owned string per observed key.
    if (key) {
        key = &*keys.insert(*key).first;
    }
    rows.push_back({static_cast<uint64_t>(ns), id, a, b, c, key, event});
}

void Flush()
{
    if (!Enabled()) {
        return;
    }
    std::ofstream out(path);
    out << "# sample_every=" << sampleEvery << " max_events=" << limit
        << " dropped=" << dropped << '\n';
    out << "event,ns,shard,replica,id,a,b,c,key_hex\n";
    for (const Row &row : rows) {
        out << eventNames[static_cast<unsigned>(row.event)] << ',' << row.ns
            << ',' << shard << ',' << replica << ',' << row.id << ',' << row.a
            << ',' << row.b << ',' << row.c << ',';
        if (row.key) {
            constexpr char digits[] = "0123456789abcdef";
            for (unsigned char ch : *row.key) {
                out << digits[ch >> 4] << digits[ch & 15];
            }
        }
        out << '\n';
    }
    out.close();
    if (!out) {
        std::cerr << "Failed to write protocol trace " << path << '\n';
    }
    if (dropped) {
        std::cerr << "Protocol trace dropped " << dropped << " events in " << path << '\n';
    }
    path.clear();
}

} // namespace protocol_trace
#endif
