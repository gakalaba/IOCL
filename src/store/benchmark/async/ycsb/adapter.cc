#include <arpa/inet.h>
#include <netinet/tcp.h>

#include <event2/buffer.h>
#include <event2/bufferevent.h>
#include <event2/listener.h>
#include <gflags/gflags.h>

#include <array>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "lib/tcptransport.h"
#include "store/strongstore/client.h"

DEFINE_uint32(port, 9876, "Loopback port for YCSB");
DEFINE_uint32(workers, 1, "Maximum simultaneous YCSB worker connections");
DEFINE_uint32(client_id, 1, "First client ID in a unique range of workers client IDs");
DEFINE_uint32(timeout_ms, 5000, "Backend request deadline in milliseconds");
DEFINE_bool(emulate_wan, false, "Use WAN-aware transaction coordinator selection");
DEFINE_uint64(clock_error, 0, "TrueTime clock error in microseconds");
DEFINE_string(protocol_mode, "vr", "vr, iocl_ct, or span-lock");
DEFINE_string(shard_config_path, "", "Client-facing shard configuration file");
DEFINE_string(net_config_path, "", "Network configuration JSON");
DEFINE_string(client_host, "", "Client host as listed in the network configuration");

namespace {

constexpr uint8_t kGet = 1;
constexpr uint8_t kPut = 2;
constexpr size_t kRequestHeader = 13;
constexpr uint32_t kMaxValueBytes = 65536;

enum class Reply : uint8_t { Ok, NotFound, Error, Unavailable };

uint64_t BigEndian(const uint8_t *bytes, size_t length) {
    uint64_t result = 0;
    for (size_t i = 0; i < length; ++i) {
        result = (result << 8) | bytes[i];
    }
    return result;
}

class Worker {
public:
    Worker(TCPTransport &transport, strongstore::LinearizableProtocol protocol,
           strongstore::NetworkConfiguration &network, const std::string &region,
           transport::Configuration &config, uint32_t clientId)
        : transport_(transport),
          client_(protocol == strongstore::PROTO_STRONG ? strongstore::SS : strongstore::LIN,
                  protocol, network, region, config, clientId, config.g, -1,
                  &transport, &partitioner_, clock_, false, 1.0, 1, FLAGS_emulate_wan),
          session_(client_.BeginSession()) {}

    ~Worker() {
        Disconnect();
        if (retries_ != 0) {
            Notice("YCSB Spanner transaction retries: %lu", static_cast<unsigned long>(retries_));
        }
    }

    bool Available() const { return socket_ == nullptr && !pending_; }

    void Attach(evutil_socket_t fd) {
        int enabled = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled));
        socket_ = bufferevent_socket_new(transport_.EventBase(), fd, BEV_OPT_CLOSE_ON_FREE);
        if (!socket_) {
            evutil_closesocket(fd);
            return;
        }
        expired_ = false;
        bufferevent_setcb(socket_, ReadCallback, nullptr, EventCallback, this);
        bufferevent_setwatermark(socket_, EV_READ, kRequestHeader, kRequestHeader + kMaxValueBytes);
        bufferevent_enable(socket_, EV_READ | EV_WRITE);
    }

private:
    static void ReadCallback(bufferevent *, void *arg) {
        static_cast<Worker *>(arg)->Read();
    }

    static void EventCallback(bufferevent *, short events, void *arg) {
        if (events & (BEV_EVENT_EOF | BEV_EVENT_ERROR | BEV_EVENT_TIMEOUT)) {
            static_cast<Worker *>(arg)->Disconnect();
        }
    }

    void Disconnect() {
        if (socket_) {
            bufferevent_free(socket_);
            socket_ = nullptr;
        }
    }

    void Read() {
        if (pending_ || expired_) {
            return;
        }
        auto *input = bufferevent_get_input(socket_);
        std::array<uint8_t, kRequestHeader> header{};
        if (evbuffer_copyout(input, header.data(), header.size()) != static_cast<ssize_t>(header.size())) {
            return;
        }
        const auto op = header[0];
        const auto size = BigEndian(header.data() + 9, 4);
        if ((op != kGet && op != kPut) || size > kMaxValueBytes || (op == kGet && size != 0)) {
            Disconnect();
            return;
        }
        if (evbuffer_get_length(input) < header.size() + size) {
            return;
        }
        evbuffer_drain(input, header.size());
        auto key = std::to_string(BigEndian(header.data() + 1, 8));
        std::string value(size, '\0');
        if (size != 0) {
            evbuffer_remove(input, &value[0], size);
        }

        pending_ = true;
        bufferevent_disable(socket_, EV_READ);
        timer_ = transport_.Timer(FLAGS_timeout_ms, [this]() {
            timer_ = -1;
            expired_ = true;
            Send(Reply::Unavailable, {});
        });
        if (client_.IsLinearizeable()) {
            client_.BeginAppRequest(session_);
            client_.SendOperation(session_, op == kGet ? "get" : "put", key, value,
                [this, op](int status, const std::string &result, const auto &) {
                    Finish(status == REPLY_OK ? Reply::Ok :
                           (op == kGet && status == REPLY_FAIL ? Reply::NotFound : Reply::Error),
                           op == kGet && status == REPLY_OK ? result : std::string{});
                },
                [this](int, const std::string &, const auto &) {
                    Finish(Reply::Unavailable);
                }, FLAGS_timeout_ms);
            return;
        }

        operation_ = op;
        key_ = std::move(key);
        value_ = std::move(value);
        client_.Begin(session_);
        ExecuteTransaction();
    }

    void ExecuteTransaction() {
        if (operation_ == kGet) {
            client_.Get(session_, key_,
                [this](int status, const std::string &, const std::string &result, Timestamp) {
                    CompleteTransaction(status, result);
                },
                [this](int, const std::string &) { CompleteTransaction(REPLY_TIMEOUT); },
                FLAGS_timeout_ms);
        } else {
            client_.Put(session_, key_, value_,
                [this](int status, const std::string &, const std::string &) {
                    CompleteTransaction(status);
                },
                [this](int, const std::string &, const std::string &) { CompleteTransaction(REPLY_TIMEOUT); },
                FLAGS_timeout_ms);
        }
    }

    void CompleteTransaction(int status, const std::string &value = {}) {
        if (status != REPLY_OK) {
            client_.Abort(session_,
                [this, status]() {
                    if (status == REPLY_FAIL) {
                        RetryTransaction();
                    } else if (status == REPLY_NOT_FOUND) {
                        Finish(Reply::NotFound);
                    } else {
                        Finish(status == REPLY_TIMEOUT ? Reply::Unavailable : Reply::Error);
                    }
                },
                [this]() { Finish(Reply::Unavailable); }, FLAGS_timeout_ms);
            return;
        }
        client_.Commit(session_,
            [this, value](transaction_status_t result) {
                if (result == ABORTED_SYSTEM) {
                    RetryTransaction();
                } else if (result == COMMITTED) {
                    Finish(Reply::Ok, value);
                } else {
                    Finish(Reply::Error);
                }
            },
            [this]() { Finish(Reply::Unavailable); }, FLAGS_timeout_ms);
    }

    void RetryTransaction() {
        // Let the abort or commit callback unwind before reusing the client slots.
        // The original request timer also covers every retry.
        transport_.Timer(0, [this]() {
            if (expired_ || !socket_) {
                Finish(Reply::Unavailable);
                return;
            }
            ++retries_;
            client_.Retry(session_);
            ExecuteTransaction();
        });
    }

    void Finish(Reply status, const std::string &value = {}) {
        if (timer_ != -1) {
            transport_.CancelTimer(timer_);
            timer_ = -1;
        }
        pending_ = false;
        if (socket_ && !expired_) {
            Send(status, value);
            if (status != Reply::Unavailable) {
                bufferevent_enable(socket_, EV_READ);
            }
        }
    }

    void Send(Reply status, const std::string &value) {
        if (!socket_) {
            return;
        }
        uint32_t size = static_cast<uint32_t>(value.size());
        const uint8_t header[] = {
            static_cast<uint8_t>(status), static_cast<uint8_t>(size >> 24),
            static_cast<uint8_t>(size >> 16), static_cast<uint8_t>(size >> 8), static_cast<uint8_t>(size)
        };
        bufferevent_write(socket_, header, sizeof(header));
        if (!value.empty()) {
            bufferevent_write(socket_, value.data(), value.size());
        }
    }

    TCPTransport &transport_;
    DefaultPartitioner partitioner_;
    TrueTime clock_{FLAGS_clock_error};
    strongstore::Client client_;
    Session &session_;
    bufferevent *socket_ = nullptr;
    bool pending_ = false;
    bool expired_ = false;
    int timer_ = -1;
    uint8_t operation_ = 0;
    std::string key_;
    std::string value_;
    uint64_t retries_ = 0;
};

using WorkerPool = std::vector<std::unique_ptr<Worker>>;

void Accept(evconnlistener *, evutil_socket_t fd, sockaddr *, int, void *arg) {
    auto &workers = *static_cast<WorkerPool *>(arg);
    for (auto &worker : workers) {
        if (worker->Available()) {
            worker->Attach(fd);
            return;
        }
    }
    std::cerr << "YCSB adapter has no free worker slots\n";
    evutil_closesocket(fd);
}

} // namespace

int main(int argc, char **argv) {
    gflags::SetUsageMessage("Bridge a local YCSB worker to an IOCL client session");
    gflags::ParseCommandLineFlags(&argc, &argv, true);
    auto protocol = strongstore::PROTO_VR;
    if (FLAGS_protocol_mode == "iocl_ct") {
        protocol = strongstore::PROTO_IOCL_CT;
    } else if (FLAGS_protocol_mode == "span-lock") {
        protocol = strongstore::PROTO_STRONG;
    } else if (FLAGS_protocol_mode != "vr") {
        std::cerr << "Unknown protocol mode\n";
        return 1;
    }
    if (FLAGS_port == 0 || FLAGS_port > 65535 || FLAGS_workers == 0 || FLAGS_timeout_ms == 0 ||
        FLAGS_client_id == 0 ||
        FLAGS_workers - 1 > std::numeric_limits<uint32_t>::max() - FLAGS_client_id) {
        std::cerr << "Invalid port, worker count, timeout, or client ID range\n";
        return 1;
    }

    std::ifstream shardFile(FLAGS_shard_config_path);
    std::ifstream networkFile(FLAGS_net_config_path);
    if (!shardFile || !networkFile || FLAGS_client_host.empty()) {
        std::cerr << "Supply --shard_config_path, --net_config_path, and --client_host\n";
        return 1;
    }

    transport::Configuration config(shardFile);
    strongstore::NetworkConfiguration network(config, networkFile);
    const auto region = network.GetRegion(FLAGS_client_host);
    TCPTransport transport;
    WorkerPool workers;
    for (uint32_t i = 0; i < FLAGS_workers; ++i) {
        workers.emplace_back(new Worker(transport, protocol, network, region, config, FLAGS_client_id + i));
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(static_cast<uint16_t>(FLAGS_port));
    std::unique_ptr<evconnlistener, decltype(&evconnlistener_free)> listener(
        evconnlistener_new_bind(transport.EventBase(), Accept, &workers, LEV_OPT_CLOSE_ON_FREE | LEV_OPT_REUSEABLE,
                                -1, reinterpret_cast<sockaddr *>(&address), sizeof(address)),
        evconnlistener_free);
    if (!listener) {
        std::cerr << "Unable to listen on loopback port " << FLAGS_port << '\n';
        return 1;
    }
    std::cerr << "YCSB adapter listening on 127.0.0.1:" << FLAGS_port << '\n';
    transport.Run();
}
