// baton-server entry point: parse flags, replay the WAL, then serve forever.

#include <cstdlib>
#include <iostream>
#include <string>

#include "baton/clock.h"
#include "baton/event_loop.h"
#include "baton/mutation.h"
#include "baton/task_store.h"
#include "baton/wal.h"

namespace {

void usage() {
    std::cerr << "usage: baton-server [--host ADDR] [--port N] [--wal PATH | --no-wal]"
                 " [--lease-ms N] [--no-group-commit]\n"
                 "  defaults: --host 0.0.0.0 --port 7000 --wal baton.wal --lease-ms 60000\n"
                 "  --no-wal: keep everything in memory only; all state is lost on exit\n"
                 "  --lease-ms: how long a claim lasts without a heartbeat (short values are for "
                 "tests)\n"
                 "  --no-group-commit: fsync after every write request (benchmarks only)\n";
}

}  // namespace

int main(int argc, char** argv) {
    baton::ServerConfig config;
    baton::TimeMs lease_ms = baton::kDefaultLeaseMs;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                usage();
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--host") config.host = next();
        else if (arg == "--port") config.port = static_cast<uint16_t>(std::stoi(next()));
        else if (arg == "--wal") config.wal_path = next();
        else if (arg == "--no-wal") config.use_wal = false;
        else if (arg == "--no-group-commit") config.group_commit = false;
        else if (arg == "--lease-ms") {
            long long v = std::atoll(next().c_str());
            if (v <= 0) {
                std::cerr << "baton-server: --lease-ms must be a positive number of milliseconds\n";
                return 2;
            }
            lease_ms = static_cast<baton::TimeMs>(v);
        }
        else if (arg == "-h" || arg == "--help") { usage(); return 0; }
        else { usage(); return 2; }
    }

    try {
        baton::SystemClock clock;
        // The shim heartbeats every 20 s by default. With a lease shorter than about three of
        // those, real agents would lose their tasks between heartbeats. Fine for tests, which
        // don't use the shim; say so loudly in case someone runs it for real.
        constexpr baton::TimeMs kShimHeartbeatMs = 20'000;
        if (lease_ms < 3 * kShimHeartbeatMs) {
            std::cerr << "warning: --lease-ms " << lease_ms
                      << " is shorter than three shim heartbeats (20 s each by default). Agents "
                         "using the shim will lose their tasks; use this only for tests.\n";
        }
        baton::TaskStore store(lease_ms);

        if (!config.use_wal) {
            // In-memory mode: nothing to replay, nothing to write. The loop still holds replies
            // until its (now no-op) commit point, so behavior matches the durable mode.
            baton::Server server(config, store, nullptr, clock);
            server.run();  // prints the address it listens on
            return 0;
        }

        // 1. Rebuild state from the log through the same apply() the live server uses.
        baton::ReplayResult replay = baton::replay_wal(config.wal_path);
        for (const auto& record : replay.records) store.apply(baton::from_record(record));
        store.rearm_leases(clock.now());
        std::cerr << "replayed " << replay.records.size() << " records from " << config.wal_path
                  << (replay.truncated_tail ? " (truncated a torn tail)" : "") << "\n";

        // 2. Open the log for appending and start serving.
        baton::WalWriter wal(config.wal_path);
        baton::Server server(config, store, &wal, clock);
        server.run();
        std::cerr << "wal: " << wal.records_synced() << " records in " << wal.fsyncs()
                  << " fsyncs\n";
    } catch (const std::exception& e) {
        std::cerr << "baton-server: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
