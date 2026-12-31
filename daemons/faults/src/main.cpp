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
 * @file daemons/faults/src/main.cpp
 * @brief faults daemon main (thin shell, REQ §7.5). Purely passive: reads the
 *
 * kernel ring from the start on launch (backfill) and follows it.
 *
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <cstdio>

#include "instr/common/config_sink.h"
#include "instr/common/daemon_skeleton.h"
#include "instr/common/log.h"
#include "instr/common/version_gen.h"
#include "instr/ctrl/ctrl.h"
#include "instr/faults/daemon.h"
#include "instr/platform/factory.h"
#include "instr/common/filesystem.h"

/// @brief Daemon entry: parse args, wire domain/transport, serve until stopped.
int main(int argc, char** argv)
{
    auto args = instr::parse_daemon_args(argc, argv, "faults");
    if (args.help)
    {
        std::printf("faults — passive kernel-log fault detection (Acadia Instrumentation)\n"
                    "usage: faults [--socket PATH] [--hub PATH] [--root PATH]\n"
                    "       [--platform native|simulated] [--help]\n");
        return 0;
    }
    std::atomic<bool> stop{false};
    instr::install_signal_handlers(stop);
    instr::StderrSink stderr_sink;
    const std::string log_root = args.root.empty() ? "/var/log/instrumentation" : args.root + "/var/log/instrumentation";
    instr::FileSink file_sink(log_root + "/faults.log");
    instr::TeeSink sink({&stderr_sink, &file_sink});
    instr::SystemTimeSource ts;
    instr::Logger log(sink, ts);

    std::string root = args.root.empty() ? "/" : args.root;
    // §5: the same binary runs against the simulated platform on a build host.
    bool platform_known = true;
    auto plat_owned = instr::platform::make_platform(args.platform, root, &platform_known);
    if (!platform_known) log.warning(args.name, "unknown --platform '" + args.platform + "', using native");
    instr::platform::IPlatform& plat = *plat_owned;
    instr::faults::FaultsCore core;

    // Rules are data: default set ships with the image; HQ may push new
    // signatures as configuration (written by istate). The istate-seeded /pst
    // copy is preferred (it survives OTA updates); the rootfs copy is the
    // factory fallback when /pst has not been provisioned yet (task 007).
    instr::NativeFileSystem fs;
    std::string rules_used;
    auto rules_txt = instr::read_first_available(fs, {root + "/pst/system/faults/fault-rules.yaml", root + "/etc/instrumentation/fault-rules.yaml"}, &rules_used);
    if (rules_txt.ok()) log.info("faults", "fault rules loaded from " + rules_used);
    if (rules_txt.ok())
    {
        // Validate against the shipped fault-rules schema (loud rejection of a
        // malformed rule set rather than silent defaults).
        instr::JValue rules_schema = instr::JValue::object();
        auto rs_txt = fs.read(root + "/usr/share/instrumentation/schemas/fault-rules.schema.json");
        if (rs_txt.ok())
        {
            auto parsed = instr::load_schema_text(*rs_txt);
            if (parsed.ok()) rules_schema = *parsed;
        }
        instr::Error e = core.load_rules(*rules_txt, rules_schema.size() > 0 ? &rules_schema : nullptr);
        if (!e.ok()) std::fprintf(stderr, "faults: %s\n", e.str().c_str());
    }

    // The daemon's JSON Schema ships in the image; configuration itself comes
    // from istate over the channel (R4), never from a file read here.
    auto schema = instr::load_daemon_schema(fs, root, "faults");
    if (!schema.ok()) log.warning("faults", "no JSON Schema installed: " + schema.error.str() + " — deliveries will be applied unvalidated");

    auto table = instr::faults::build_faults_table(&core);
    std::string run_dir = root + "/run/instrumentation";
    std::string ctrl_path = args.socket_override.empty() ? run_dir + "/faults-ctrl.sock" : args.socket_override;
    instr::ctrl::CtrlServer ctrl(&table, ctrl_path);
    auto e = ctrl.start();
    if (!e.ok())
    {
        std::fprintf(stderr, "faults: ctrl server failed: %s\n", e.str().c_str());
        return 1;
    }
    std::string hub = args.hub_socket.empty() ? run_dir + "/faults.sock" : args.hub_socket;
    instr::faults::FaultsSpoke spoke(&core, &log, &table, instr::transport::uds_target(hub), INSTR_VERSION);
    if (schema.ok()) spoke.set_schema(*schema);
    spoke.start();

    // Backfill first: the kernel boot log is the most diagnostic window there
    // is, and faults starts after userspace. Then follow it continuously —
    // §7.5 is real-time monitoring, not a single read at startup.
    instr::faults::FaultFollower follower(&core, &plat, &ts, &log);
    follower.backfill();
    follower.start();

    instr::sd_notify_ready();
    instr::run_until_stop(stop, {});
    follower.stop();
    spoke.stop();
    ctrl.stop();
    return 0;
}