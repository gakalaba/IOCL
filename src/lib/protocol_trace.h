#ifndef IOCL_PROTOCOL_TRACE_H
#define IOCL_PROTOCOL_TRACE_H

#ifdef ENABLE_PROTOCOL_TRACE

#include <cstdint>
#include <string>

namespace protocol_trace {

enum class Event : uint8_t {
    BENCH_PHASE,
    IOCL_CLIENT_SEND,
    IOCL_CLIENT_REPLY,
    IOCL_INGRESS,
    IOCL_ARRIVE,
    IOCL_PERSIST,
    IOCL_FIRST_ACKS,
    IOCL_EARLY_FIRST_ACK,
    IOCL_POQ_ENTER,
    IOCL_READY,
    IOCL_ORDERED,
    IOCL_CAN_ACK,
    IOCL_FINAL_SEND,
    IOCL_FINAL_SEND_LATE,
    IOCL_FINAL_ACKS,
    IOCL_REPLICATED,
    IOCL_EXECUTE,
    SPANNER_TOUCH,
    SPANNER_BEGIN,
    SPANNER_ATTEMPT,
    SPANNER_RETRY_WAIT,
    SPANNER_RETRY_START,
    SPANNER_FINISH,
    SPANNER_LOCK_WAIT,
    SPANNER_GET_WAIT,
    SPANNER_GET_RESUME,
    SPANNER_GET_ABORT,
    SPANNER_PREPARE_WAIT,
    SPANNER_PREPARE_RECHECK,
    SPANNER_PREPARE_ACQUIRED,
    SPANNER_ABORT,
    SPANNER_COMMIT,
};

// The benchmark and server each record on their transport event-loop thread.
void Init(const std::string &process, int shard = -1, int replica = -1);
bool Enabled();
bool Selected(uint64_t id);
void Record(uint64_t id, Event event, uint64_t a = 0, uint64_t b = 0,
            uint64_t c = 0, const std::string *key = nullptr);
void Flush();

} // namespace protocol_trace

#define RECORD_PROTOCOL_EVENT(id, event, ...) \
    do { \
        if (protocol_trace::Selected(id)) { \
            protocol_trace::Record(id, protocol_trace::Event::event, __VA_ARGS__); \
        } \
    } while (false)

#endif
#endif
