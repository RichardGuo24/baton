#include "baton/event_loop.h"

#include <arpa/inet.h>    // inet_pton
#include <fcntl.h>        // O_NONBLOCK
#include <netinet/in.h>   // sockaddr_in
#include <netinet/tcp.h>  // TCP_NODELAY
#include <signal.h>       // sigset_t, sigprocmask
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <unistd.h>  // read, close

#include <cerrno>
#include <cstring>  // strerror
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>

#include "baton/mutation.h"
#include "baton/protocol.h"

namespace baton {

namespace {

// Turn a failed syscall into an exception with the reason in it. Only used during setup; once the
// loop is running, per-connection errors close that connection instead of stopping the server.
[[noreturn]] void fail(const std::string& what) {
    throw std::runtime_error(what + ": " + std::strerror(errno));
}

}  // namespace

Server::Server(ServerConfig config, TaskStore& store, WalWriter* wal, const Clock& clock)
    : config_(std::move(config)), store_(store), wal_(wal), clock_(clock) {}

Server::~Server() {
    // Every fd we opened is ours to close. Closing an fd also removes it from the epoll set.
    for (auto& [fd, _] : conns_) ::close(fd);
    if (listen_fd_ >= 0) ::close(listen_fd_);
    if (signal_fd_ >= 0) ::close(signal_fd_);
    if (epoll_fd_ >= 0) ::close(epoll_fd_);
}

// ---------------------------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------------------------

void Server::open_listener() {
    // SOCK_NONBLOCK: accept() must never block the loop. With a blocking listener, a client that
    // connects and resets before we call accept() could leave us stuck waiting for the next one.
    // SOCK_CLOEXEC: don't leak the fd into child processes (good hygiene; we never exec today).
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0) fail("socket");

    // SO_REUSEADDR lets us bind again right after a restart. Without it, connections from the
    // previous run that are still in TIME_WAIT make bind() fail with EADDRINUSE for ~60 s, which
    // is exactly when you want the server back (crash tests restart it constantly).
    int one = 1;
    if (::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) < 0) fail("setsockopt");

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(config_.port);  // network byte order (big-endian)
    if (::inet_pton(AF_INET, config_.host.c_str(), &addr.sin_addr) != 1) {
        throw std::runtime_error("--host must be an IPv4 address like 127.0.0.1, got '" +
                                 config_.host + "'");
    }
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0) {
        fail("bind " + config_.host + ":" + std::to_string(config_.port));
    }
    // The backlog is how many finished handshakes the kernel queues for us before we accept().
    if (::listen(listen_fd_, SOMAXCONN) < 0) fail("listen");

    // With --port 0 the kernel picks a free port; ask which one so we can print it (tests use this).
    socklen_t len = sizeof addr;
    if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) < 0) fail("getsockname");
    config_.port = ntohs(addr.sin_port);
}

void Server::open_signalfd() {
    // Turn SIGINT/SIGTERM into something epoll can wait on. The usual alternative, a signal
    // handler, runs at an arbitrary point in the middle of our code and may only touch
    // async-signal-safe things. With signalfd the signal just becomes a readable fd, handled at a
    // normal point in the loop like any other event.
    // The signals must be blocked first, or the default action (terminate) still happens.
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    if (::sigprocmask(SIG_BLOCK, &mask, nullptr) < 0) fail("sigprocmask");
    signal_fd_ = ::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (signal_fd_ < 0) fail("signalfd");
}

// ---------------------------------------------------------------------------------------------
// The loop
// ---------------------------------------------------------------------------------------------

void Server::run() {
    open_listener();
    open_signalfd();

    epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd_ < 0) fail("epoll_create1");

    // We use epoll in its default LEVEL-triggered mode: epoll_wait keeps reporting an fd for as
    // long as it is readable (or writable), not just once when it becomes so. That means we may
    // read only part of what is available and simply get told again next iteration, instead of
    // being forced to drain every socket until EAGAIN (edge-triggered), where forgetting to drain
    // one socket silently stalls that client forever.
    for (int fd : {listen_fd_, signal_fd_}) {
        epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.fd = fd;
        if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &ev) < 0) fail("epoll_ctl add");
    }

    std::cerr << "listening on " << config_.host << ":" << config_.port
              << (wal_ ? "" : " (--no-wal: state is in memory only)") << std::endl;

    constexpr int kMaxEvents = 64;
    epoll_event events[kMaxEvents];
    running_ = true;
    while (running_) {
        // Step 1. Wait for something to happen: a client, a signal, or the next lease expiry.
        int n = ::epoll_wait(epoll_fd_, events, kMaxEvents, epoll_timeout_ms());
        if (n < 0) {
            if (errno == EINTR) continue;  // interrupted by a signal (e.g. a debugger); just retry
            fail("epoll_wait");
        }

        // Steps 2 and 3. Accept, read, and handle every complete line. Replies are held.
        for (int i = 0; i < n; ++i) {
            int fd = events[i].data.fd;
            uint32_t ev = events[i].events;

            if (fd == listen_fd_) {
                accept_all();
                continue;
            }
            if (fd == signal_fd_) {
                signalfd_siginfo info;
                if (::read(signal_fd_, &info, sizeof info) == sizeof info) {
                    std::cerr << "got signal " << info.ssi_signo << ", shutting down" << std::endl;
                }
                running_ = false;  // finish this iteration (commit + reply), then leave the loop
                continue;
            }

            auto it = conns_.find(fd);
            if (it == conns_.end()) continue;
            Connection& c = it->second;
            if (c.closing) continue;  // already given up on this one earlier in the iteration

            // EPOLLHUP/EPOLLERR are always reported, even if we did not ask for them. Reading is
            // the simplest way to find out what happened: read() returns 0 (EOF) or an error.
            if ((ev & (EPOLLIN | EPOLLHUP | EPOLLERR)) && !c.stop_reading) on_readable(c);
            if ((ev & (EPOLLOUT | EPOLLHUP | EPOLLERR)) && !c.closing) flush(c);
        }

        // Step 4. Expire leases that ran out, AFTER this iteration's requests. So a heartbeat
        // arriving in the same iteration as its lease's expiry wins, and the agent keeps the task.
        expire_leases();

        // Steps 5-7. One fsync for everything appended above, then release the held replies.
        commit_and_release_replies();

        close_marked();
    }
}

// ---------------------------------------------------------------------------------------------
// Connections
// ---------------------------------------------------------------------------------------------

void Server::accept_all() {
    // Several clients may be waiting in the backlog. Accepting all of them now saves one
    // epoll_wait round trip per client (level-triggered would also just tell us again).
    while (true) {
        int fd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;  // backlog is empty
            if (errno == EINTR || errno == ECONNABORTED) continue;  // client gave up; next one
            // EMFILE/ENFILE (out of fds) and anything else: log and stop for this iteration.
            // Known gap: with level-triggered epoll the listener stays readable, so if we are out
            // of fds we will spin here until one frees up. Fine at this scale.
            std::cerr << "accept: " << std::strerror(errno) << std::endl;
            return;
        }

        // Replies are small and latency matters, so turn off Nagle's algorithm. Otherwise the
        // kernel may hold a small reply back waiting to batch it with more data, and combined with
        // the client's delayed ACK that can add ~40 ms to a request.
        int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

        Connection& c = conns_[fd];
        c.fd = fd;
        epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.fd = fd;
        if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &ev) < 0) {
            std::cerr << "epoll_ctl add client: " << std::strerror(errno) << std::endl;
            ::close(fd);
            conns_.erase(fd);
            continue;
        }
        c.events = EPOLLIN;
    }
}

void Server::on_readable(Connection& c) {
    // One read() per wakeup, not "read until EAGAIN". Level-triggered epoll will report the
    // socket again next iteration if more is waiting, and reading a bounded amount per client per
    // iteration stops one fast client from starving everyone else.
    char buf[64 * 1024];
    ssize_t n = ::read(c.fd, buf, sizeof buf);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return;  // try again later
        mark_for_close(c);  // ECONNRESET etc.: the client is gone, nobody to reply to
        return;
    }
    if (n == 0) {
        // EOF: the client will send no more requests. It may still be waiting for replies to the
        // ones it already sent (e.g. `printf '...\n' | nc`), so answer complete lines first and
        // close once our output is flushed. A partial line at EOF can never complete: drop it.
        c.stop_reading = true;
        c.in_buf.clear();
        update_interest(c);
        // Safe to close now if nothing is queued: we read at most once per connection per
        // iteration, so the read that saw EOF cannot have produced held replies for this client.
        // If output is still queued, flush() closes the connection once it drains.
        if (c.unsent() == 0) mark_for_close(c);
        return;
    }

    // TCP is a byte stream, not a message stream: one read() can return half a request, or three
    // requests and the start of a fourth. Append to in_buf and only handle complete lines.
    c.in_buf.append(buf, static_cast<size_t>(n));

    size_t start = 0;
    while (true) {
        size_t nl = c.in_buf.find('\n', start);
        if (nl == std::string::npos) break;
        std::string_view line(c.in_buf.data() + start, nl - start);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);  // tolerate CRLF (telnet)
        if (!line.empty()) handle_line(c, line);
        start = nl + 1;
    }
    // Erase all handled lines at once. Erasing after each line would shift the rest of the
    // buffer every time: quadratic in the number of pipelined requests.
    c.in_buf.erase(0, start);

    if (c.in_buf.size() > kMaxLineBytes) {
        held_.push_back({c.fd, error_response(0, ErrorCode::BadRequest,
                                              "Request line is longer than 1 MiB without a "
                                              "newline. Send one JSON object per line.")});
        c.stop_reading = true;  // close after the error reply is flushed
        c.in_buf.clear();
        update_interest(c);
    }
}

void Server::handle_line(Connection& c, std::string_view line) {
    // No exception may escape into the loop: one bad request must never take the server down.
    // Every failure becomes an error reply to the client that sent it.
    std::string reply;
    uint64_t req_id = 0;
    try {
        Request req = parse_request(line);
        req_id = req.req_id;
        TimeMs now = clock_.now();

        if (req.op == Op::List) {
            reply = ok_response(req_id, store_.list(req.state_filter, now));
        } else if (req.op == Op::Heartbeat) {
            auto r = store_.heartbeat(req.agent, *req.task, now);
            if (auto* err = std::get_if<StoreError>(&r)) {
                reply = error_response(req_id, err->code, err->message, err->extra);
            } else {
                reply = ok_response(req_id, {{"lease_expiry", std::get<TimeMs>(r)}});
            }
        } else {
            PrepareResult p = store_.prepare(req, now);
            if (auto* err = std::get_if<StoreError>(&p)) {
                reply = error_response(req_id, err->code, err->message, err->extra);
            } else {
                const Mutation& m = std::get<Mutation>(p);
                // Order: encode, apply, append.
                //  - Encode first because it is the step that can fail on bad input, and it
                //    changes nothing. Failing here leaves memory and log both untouched.
                //  - Apply before append so that if apply() ever throws, the record never reaches
                //    the log. apply() is deterministic, so a logged record that threw live would
                //    throw again on every replay and the server could never restart.
                //  - Append only copies bytes into the WAL buffer and cannot fail short of running
                //    out of memory.
                // This is still write-AHEAD where it matters: no reply leaves until the fsync in
                // commit_and_release_replies(). Applying now, not after the fsync, is what lets
                // the next request in this batch see this change (see "the double claim" in
                // docs/walkthrough-week1.md).
                std::optional<Record> record;
                if (wal_) record = to_record(m);
                reply = ok_response(req_id, store_.apply(m));
                if (record) {
                    wal_->append(*record);
                    // Benchmark mode: one fsync per request, the cost group commit avoids. A
                    // failure must stop the server like the normal commit point does, so the
                    // catch blocks below rethrow WalError instead of turning it into a reply.
                    if (!config_.group_commit) wal_->sync();
                }
            }
        }
    } catch (const WalError&) {
        // A failed write or fsync is not this request's fault, and continuing would serve state
        // that may not be on disk (fsyncgate). Leave run(); main exits; replay recovers.
        throw;
    } catch (const ProtocolError& e) {
        reply = error_response(e.req_id(), ErrorCode::BadRequest,
                               std::string("Bad request: ") + e.what() +
                                   ". Fix the request and send it again.");
    } catch (const std::exception& e) {
        reply = error_response(req_id, ErrorCode::Internal,
                               std::string("Internal server error: ") + e.what() +
                                   ". Try again; if it keeps happening, report it.");
    }
    // Held, not written: nothing leaves the server until the commit point.
    held_.push_back({c.fd, std::move(reply)});
}

// How long epoll_wait may sleep: until the earliest lease expiry, or forever if nothing is held.
//
// This is what makes the loop a timer. With no clients sending anything, it still wakes up when a
// lease runs out, so a dead agent's task is reclaimed on time, not whenever the next request
// happens to arrive.
//
// The earliest heap entry may be stale (renewed or completed since). Then we wake up early, find
// nothing to expire, and compute a new timeout: harmless. If the expiry is already due, return 0
// so epoll_wait only polls.
int Server::epoll_timeout_ms() const {
    std::optional<TimeMs> next = store_.next_expiry();
    if (!next) return -1;  // no leases: sleep until a client or a signal wakes us
    TimeMs now = clock_.now();
    if (*next <= now) return 0;
    // epoll_wait takes an int; clamp rather than overflow for very long leases.
    TimeMs wait = *next - now;
    return wait > static_cast<TimeMs>(std::numeric_limits<int>::max())
               ? std::numeric_limits<int>::max()
               : static_cast<int>(wait);
}

// Turn every lease that has run out into a logged ExpireM, the same way a request's mutation is
// handled: encode, apply, append. The fsync in commit_and_release_replies covers these too, so the
// task goes back to Open on disk in the same commit as everything else this iteration. No client
// is waiting on these records; any later claim of the task is answered only after its own fsync,
// which comes after this one in the log.
//
// Not wrapped in try/catch: unlike a request, nothing here depends on client input, so a throw is
// a server bug. Letting it leave run() makes main exit, and replay rebuilds from the log (the heap
// entries popped here are rebuilt by rearm_leases).
void Server::expire_leases() {
    for (const ExpireM& e : store_.collect_expired(clock_.now())) {
        Mutation m = e;
        std::optional<Record> record;
        if (wal_) record = to_record(m);
        store_.apply(m);
        if (record) wal_->append(*record);
    }
}

void Server::commit_and_release_replies() {
    // Step 5: the group-commit point. One fsync makes every record appended this iteration
    // durable. If it throws, the exception leaves run(): memory already contains changes that
    // may not be on disk, and the only safe thing is to stop and let replay rebuild from the log.
    // The held replies are dropped, so no client is ever told "ok" about a lost change.
    // Checked separately from held_ on purpose: every appended record today comes with a held
    // reply, but week 3's lease expiry appends records that no client is waiting on.
    if (wal_ && wal_->pending_bytes() > 0) wal_->sync();
    if (held_.empty()) return;

    // Step 6: release replies in arrival order. Every reply, including reads and errors, waited
    // for the fsync, so a client can never see state that a crash could still take back, and
    // replies on one connection stay in the same order as its requests.
    for (HeldReply& r : held_) {
        auto it = conns_.find(r.fd);
        // Safe to look up by fd: closes are deferred to the end of the iteration (close_marked),
        // so an fd cannot be closed and reused by a new client between hold and release.
        if (it == conns_.end() || it->second.closing) continue;
        it->second.out_buf += r.line;
    }

    // Step 7: try to write each connection that got something. Most replies fit in the socket
    // buffer and go out right here, without waiting for an EPOLLOUT event.
    for (HeldReply& r : held_) {
        auto it = conns_.find(r.fd);
        if (it != conns_.end() && !it->second.closing && it->second.unsent() > 0) {
            flush(it->second);
        }
    }
    held_.clear();
}

void Server::flush(Connection& c) {
    while (c.unsent() > 0) {
        // send() may write only part of what we ask (a "short write") when the socket's send
        // buffer is nearly full, e.g. a slow client or a large list reply. Whatever was not
        // written stays queued and we try again when epoll says the socket is writable.
        // MSG_NOSIGNAL: writing to a socket the peer closed raises SIGPIPE, whose default action
        // kills the whole process. With this flag we get an EPIPE error instead.
        ssize_t n = ::send(c.fd, c.out_buf.data() + c.out_off, c.unsent(), MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;  // socket full: wait for EPOLLOUT
            mark_for_close(c);  // EPIPE, ECONNRESET: the client is gone
            return;
        }
        // Advance an offset instead of erasing the sent bytes from the front. Erasing shifts the
        // whole remaining buffer each time: a 3 MB reply sent in 4 KB pieces would copy about
        // 750 * 1.5 MB on average, i.e. quadratic. We found this with the slow-reader test.
        c.out_off += static_cast<size_t>(n);
    }
    if (c.unsent() == 0) {
        c.out_buf.clear();
        c.out_off = 0;
    } else if (c.out_off > c.out_buf.size() / 2) {
        // Mostly sent: drop the sent prefix so the buffer does not grow forever for a client that
        // always has a little output pending. Shifting only when at least half is consumed keeps
        // the copying linear overall (each byte moves at most a constant number of times).
        c.out_buf.erase(0, c.out_off);
        c.out_off = 0;
    }
    update_interest(c);
    if (c.unsent() == 0 && c.stop_reading) mark_for_close(c);  // EOF'd client, all answered
}

void Server::update_interest(Connection& c) {
    // Ask epoll only for the events we can act on right now:
    //   EPOLLIN  unless we stopped reading this client, or its unread replies are piling up
    //            (backpressure: a client that never reads must not grow out_buf forever).
    //   EPOLLOUT only while there are unsent bytes. A socket is writable almost all the time, so with
    //            level-triggered epoll an always-on EPOLLOUT would wake us up constantly.
    uint32_t want = 0;
    if (!c.stop_reading && c.unsent() < kMaxOutBytes) want |= EPOLLIN;
    if (c.unsent() > 0) want |= EPOLLOUT;
    if (want == c.events || c.closing) return;  // nothing changed: skip the syscall

    epoll_event ev{};
    ev.events = want;
    ev.data.fd = c.fd;
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, c.fd, &ev) < 0) {
        mark_for_close(c);
        return;
    }
    c.events = want;
}

void Server::mark_for_close(Connection& c) {
    if (c.closing) return;
    c.closing = true;
    to_close_.push_back(c.fd);
}

void Server::close_marked() {
    // Closing happens here, after all of the iteration's events and replies are handled, rather
    // than the moment we notice a problem. The kernel reuses the lowest free fd number for the
    // next accept(), so if we closed fd 7 mid-iteration and accepted a new client as fd 7, a stale
    // event or held reply meant for the old client could land on the new one.
    for (int fd : to_close_) {
        ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);  // close() would also do this
        ::close(fd);
        conns_.erase(fd);
    }
    to_close_.clear();
}

}  // namespace baton
