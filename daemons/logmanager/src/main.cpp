// ============================================================================
//  Acadia Instrumentation
//
//  Copyright (C) 2026 SOCCENTRIC
//  Author: Sandesh Ghimire (sandesh@soccentric)
//
//  Licensed under AGPL-3.0-only; see the LICENSE file in the repository root.
//
//  NO WARRANTY:
//  This software is provided "AS IS", without warranty of any kind, either
//  express or implied, including but not limited to the warranties of
//  merchantability, fitness for a particular purpose, and non-infringement.
//  In no event shall SOCCENTRIC be liable for any claim, damages, or other
//  liability arising from the use of this software.
// ============================================================================
/**
 * @file daemons/logmanager/src/main.cpp
 * @brief logmanager daemon main (thin shell, REQ §7.7)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <cstdio>

#include "instr/common/config_sink.h"
#include "instr/common/daemon_skeleton.h"
#include "instr/common/log.h"
#include "instr/common/periodic.h"
#include "instr/common/version_gen.h"
#include "instr/ctrl/ctrl.h"
#include "instr/logmanager/daemon.h"
#include "instr/platform/factory.h"
#include "instr/platform/native.h"
#include "instr/common/filesystem.h"

/// @brief Daemon entry: parse args, wire domain/transport, serve until stopped.
int main(int argc, char** argv)
{
    auto args = instr::parse_daemon_args(argc, argv, "logmanager");
    if (args.help)
    {
        std::printf("logmanager — collection, rotation, tail, bundles, crash forensics\n"
                    "usage: logmanager [--socket PATH] [--hub PATH] [--root PATH]\n"
                    "       [--platform native|simulated] [--help]\n");
        return 0;
    }
    std::atomic<bool> stop{false};
    instr::install_signal_handlers(stop);
    instr::StderrSink stderr_sink;
    const std::string log_root = args.root.empty() ? "/var/log/instrumentation" : args.root + "/var/log/instrumentation";
    instr::FileSink file_sink(log_root + "/logmanager.log");
    instr::TeeSink sink({&stderr_sink, &file_sink});
    instr::SystemTimeSource ts;
    instr::Logger log(sink, ts);

    std::string root = args.root.empty() ? "/" : args.root;
    // §5: the same binary runs against the simulated platform on a build host.
    bool platform_known = true;
    auto plat_owned = instr::platform::make_platform(args.platform, root, &platform_known);
    if (!platform_known) log.warning(args.name, "unknown --platform '" + args.platform + "', using native");
    instr::platform::IPlatform& plat = *plat_owned;
    instr::NativeFileSystem fs;
    std::string base = root + "/pst/state/logs";
    fs.mkdirs(base);
    instr::logmanager::LogCore core(fs, base, ts);

    // Sources are data: config lists which logs to collect and send.
    std::vector<instr::logmanager::SourceSpec> sources = {
        {"journal-system", "journal", "kernel", "INFO", 8 << 20, 5, 7ull * 24 * 3600, true},
        {"journal-istate", "journal", "instr-istate", "INFO", 8 << 20, 5, 7ull * 24 * 3600, true},
        {"journal-networkd", "journal", "instr-networkd", "INFO", 8 << 20, 5, 7ull * 24 * 3600, true},
        {"journal-monitord", "journal", "instr-monitord", "INFO", 8 << 20, 5, 7ull * 24 * 3600, true},
        {"journal-hardware", "journal", "instr-hardware", "INFO", 8 << 20, 5, 7ull * 24 * 3600, true},
        {"journal-faults", "journal", "instr-faults", "INFO", 8 << 20, 5, 7ull * 24 * 3600, true},
        {"journal-alarms", "journal", "instr-alarms", "INFO", 8 << 20, 5, 7ull * 24 * 3600, true},
        {"journal-telemetry", "journal", "instr-telemetry", "INFO", 8 << 20, 5, 7ull * 24 * 3600, true},
        {"journal-ota", "journal", "instr-ota", "INFO", 8 << 20, 5, 7ull * 24 * 3600, true},
        {"journal-backup", "journal", "instr-backup", "INFO", 8 << 20, 5, 7ull * 24 * 3600, true},
        {"journal-logmanager", "journal", "instr-logmanager", "INFO", 8 << 20, 5, 7ull * 24 * 3600, true},
        // Application log sink (§7.7): colocated applications append here and
        // the collector picks the lines up. Shipped by default so an app on a
        // stock image is collected without a config push.
        {"app", "app", root + "/var/log/instrumentation/app.log", "INFO", 8 << 20, 5, 7ull * 24 * 3600, true},
    };
    fs.mkdirs(root + "/var/log/instrumentation");
    core.store().configure(sources);
    core.store().set_budget_bytes(128ull << 20);

    // The daemon's JSON Schema ships in the image; the configuration itself
    // arrives from istate over the channel (R4), never read from a file here.
    auto cfg_schema = instr::load_daemon_schema(fs, root, "logmanager");
    if (!cfg_schema.ok()) log.warning("logmanager", "no JSON Schema installed: " + cfg_schema.error.str() + " — deliveries will be applied unvalidated");

    auto table = instr::logmanager::build_log_table(&core);
    std::string run_dir = root + "/run/instrumentation";
    std::string ctrl_path = args.socket_override.empty() ? run_dir + "/logmanager-ctrl.sock" : args.socket_override;
    instr::ctrl::CtrlServer ctrl(&table, ctrl_path);
    // Live tail is a stream, not a snapshot (§7.7): the ctrl client opens the
    // connection with "stream":true and receives each matching line as it
    // arrives until timeout_s or the client disconnects.
    ctrl.set_stream_handler("tail", [&core](const std::string& args, instr::ctrl::StreamSink& sink) {
        auto a = instr::args_object(args);
        instr::logmanager::TailFilter f;
        if (a.ok())
        {
            std::string srcs = (*a).get_string("sources");
            size_t pos = 0;
            while (pos < srcs.size())
            {
                size_t c = srcs.find(',', pos);
                if (c == std::string::npos) c = srcs.size();
                if (c > pos) f.sources.push_back(srcs.substr(pos, c - pos));
                pos = c + 1;
            }
            f.min_level = (*a).get_string("min_level");
            f.since_mono_ns = uint64_t((*a).get_number("since_mono_ns", 0));
            f.max_rate_per_s = uint32_t((*a).get_number("max_rate_per_s", 50));
            f.timeout_s = uint32_t((*a).get_number("timeout_s", 30));
        }
        instr::logmanager::TailSession session(f, core.clock().mono_ns());
        auto emit_line = [&](const instr::logmanager::LogLine& l) -> bool {
            if (!session.accept(l, core.clock().mono_ns())) return true;
            instr::JValue o = instr::JValue::object();
            o.set("source", instr::JValue(l.source));
            o.set("level", instr::JValue(l.level));
            o.set("message", instr::JValue(l.message));
            o.set("mono_ns", instr::JValue(double(l.mono_ns)));
            return sink.send(o.dump());
        };
        // Replay the current tail (bounded), then follow live lines.
        for (const auto& src : core.store().sources())
        {
            auto lines = core.store().read_tail(src.name, 1000);
            if (!lines.ok()) continue;
            for (const auto& l : *lines)
                if (!emit_line(l)) return;
        }
        const int sub = core.subscribe_tail([&](const instr::logmanager::LogLine& l) {
            // Never block the collector on a slow client: a failed send marks
            // the sink closed and the loop below exits.
            (void)emit_line(l);
        });
        const uint64_t deadline = core.clock().mono_ns() + uint64_t(f.timeout_s) * 1'000'000'000ull;
        while (!sink.closed() && core.clock().mono_ns() < deadline)
        {
            struct timespec ts
            {
                0, 100 * 1000 * 1000
            };
            nanosleep(&ts, nullptr);
        }
        core.unsubscribe_tail(sub);
    });
    auto e = ctrl.start();
    if (!e.ok())
    {
        std::fprintf(stderr, "logmanager: ctrl server failed: %s\n", e.str().c_str());
        return 1;
    }
    std::string hub = args.hub_socket.empty() ? run_dir + "/logmanager.sock" : args.hub_socket;
    instr::logmanager::LogSpoke spoke(&core, &log, &table, instr::transport::uds_target(hub), INSTR_VERSION);
    if (cfg_schema.ok()) spoke.set_schema(*cfg_schema);

    // Bulk payload socket (§7.7): bundle-fetch hands back a handle and the
    // metadata, and the bytes are streamed from here — never through the
    // control path that also carries alarms and liveness.
    const std::string bulk_path = run_dir + "/logmanager-bulk.sock";
    core.set_bulk_socket_path(bulk_path);
    instr::ctrl::BulkServer bulk(bulk_path, [&core](const std::string& handle) { return core.bundles().payload_path(handle); });
    if (auto be = bulk.start(); !be.ok()) log.error("logmanager", "bulk socket unavailable: " + be.str() + " — bundles can be listed but not fetched");

    // Crash forensics (§7.7): resolve a coredump for a daemon from the
    // platform's coredump directory, newest first. istate asks for the capture;
    // finding the core is platform knowledge and belongs here.
    core.set_coredump_resolver([&](const std::string& daemon) -> std::string {
        const std::string dir = plat.coredump_dir();
        if (dir.empty()) return {};
        auto entries = fs.list_dir(dir);
        if (!entries.ok()) return {};
        std::string best;
        int64_t best_mtime = -1;
        for (const auto& entry : *entries)
        {
            if (entry.find(daemon) == std::string::npos) continue;
            const std::string full = fs.join(dir, entry);
            auto mt = fs.file_mtime_s(full);
            int64_t m = mt.ok() ? *mt : 0;
            if (m > best_mtime)
            {
                best_mtime = m;
                best = full;
            }
        }
        return best;
    });

    spoke.start();

    // Rotation, retention and the storage budget are enforced on a timer, not
    // when someone happens to ask (§7.7): the budget exists to stop logs
    // wedging the device, which only works if it is applied continuously.
    // The same pass rotates the daemons' own FileSink logs under the
    // configured daemon_log_* policy, which nothing else enforces.
    instr::logmanager::DaemonLogRotator rotator(fs);
    rotator.configure(core.config().daemon_logs);
    instr::PeriodicWorker prune("logmanager-prune", core.config().prune_interval_s, [&] {
        auto st = core.store().enforce_retention(ts.mono_ns(), ts.wall_ns() / 1'000'000'000ll);
        size_t daemon_rotated = rotator.enforce();
        if (st.files_removed || daemon_rotated) log.info("logmanager", "pruned " + std::to_string(st.files_removed) + " files, " + std::to_string(st.bytes_freed) + " bytes, rotated " + std::to_string(daemon_rotated) + " daemon logs");
    });
    core.set_config_listener([&](const instr::logmanager::LogCore::Config& c) {
        prune.set_interval_s(c.enabled ? c.prune_interval_s : 0.0);
        rotator.configure(c.daemon_logs);
    });
    prune.start();

    // Collection (§7.7). Without this the store is never written to and every
    // downstream feature — tail, bundles, retention — operates on an empty
    // set. Sources are re-read each pass, so an istate delivery takes effect
    // without a restart.
    instr::logmanager::LogCollector collector(&core, &plat, &fs, &ts, &log);
    collector.start();

    instr::sd_notify_ready();
    instr::run_until_stop(stop, {});
    collector.stop();
    prune.stop();
    bulk.stop();
    spoke.stop();
    ctrl.stop();
    return 0;
}