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
 * @file daemons/istate/src/hubs.cpp
 * @brief istate gRPC server wiring (REQ §3.1, §3.3): nine per-spoke hub services (one socket per daemon), the Configuration API, and the HQ session client.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/istate/hubs.h"

#include "instr/common/version_gen.h"
#include "instr/alarms/daemon.h"
#include "instr/backup/daemon.h"
#include "instr/faults/daemon.h"
#include "instr/hardware/daemon.h"
#include "instr/logmanager/daemon.h"
#include "instr/monitord/table.h"
#include "instr/networkd/daemon.h"
#include "instr/ota/daemon.h"
#include "instr/telemetry/daemon.h"
#include "instr/istate/table.h"

#include <algorithm>
#include <grp.h>
#include <pwd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <set>

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

namespace
{
struct OperationCatalogEntry
{
    std::string daemon;
    CommandTable table;
};

std::vector<OperationCatalogEntry> operation_catalog()
{
    return {
        {"istate", build_istate_table(nullptr)},         {"networkd", networkd::build_networkd_table(nullptr)}, {"monitord", monitord::build_monitor_table(nullptr)}, {"hardware", hardware::build_hardware_table(nullptr)},
        {"faults", faults::build_faults_table(nullptr)}, {"alarms", alarms::build_alarms_table(nullptr)},       {"logmanager", logmanager::build_log_table(nullptr)}, {"telemetry", telemetry::build_telemetry_table(nullptr)},
        {"ota", ota::build_ota_table(nullptr)},          {"backup", backup::build_backup_table(nullptr)},
    };
}
} // namespace

bool control_allowed(const std::string& actor, const std::string& op)
{
    if (actor != "configuration" && actor != "hq" && actor != "local") return false;
    if (actor != "hq") return true;
    // Destructive operations stay local (§3.2/§10): the command tables spell
    // them with hyphens, but a remote actor must not slip through by spelling
    // them with underscores (task 009, H4). Normalize both spellings before
    // the deny check so the gate is table-name-based, not string-luck.
    std::string normalized;
    normalized.reserve(op.size());
    for (char c : op) normalized.push_back(c == '-' ? '_' : c);
    static const std::set<std::string> hq_denied = {
        "reset", "factory_reset", "restart", "stop", "start", "apply_artifact", "rollback", "reboot", "shutdown", "spoke_control", "unit_start", "unit_stop", "unit_restart",
    };
    return hq_denied.count(normalized) == 0;
}

using transport::GenericHubMsg;
using transport::GenericSpokeMsg;
using transport::HubServiceBase;

// Socket permissions are how the call graph is enforced (§3.1, §10): each
// spoke's registration socket is mode 0660 owned instr:instr-<daemon>, so
// only that daemon's own user can dial it. A single shared group would let
// any spoke call any other's hub service, which is the N x N mesh R1 exists
// to prevent — expressed in filesystem permissions rather than in code.
//
// Running unprivileged (tests, the host harness, a container without
// CAP_CHOWN) the chown cannot succeed. That is reported once, loudly, rather
// than passed over: on a device it means the enforcement is not in place.
/// @brief Create/chown one spoke socket so only that daemon's user may connect (§3.1).
/// @param path Socket path to create/chown.
/// @param daemon Owning daemon (its user is looked up).
/// @param log Logger for diagnostics.
/// @return True when the socket was prepared.
static bool own_socket(const std::string& path, const std::string& daemon, Logger* log)
{
    if (::chmod(path.c_str(), 0660) != 0)
    {
        if (log) log->warning("istate", "cannot chmod " + path + ": " + std::strerror(errno));
        return false;
    }
    // "configuration" is the local UI peer (§3.3), which runs as its own user.
    // "application" is the colocated-application face (R5, §7.8): it is owned
    // by istate and grouped to instr-apps, because there is no single
    // application user — any number of apps join that group.
    const bool app_face = daemon == "application";
    const std::string user = app_face ? "instr-istate" : daemon == "configuration" ? "instr-configuration" : "instr-" + daemon;
    const std::string group = app_face ? "instr-apps" : "instr";
    struct passwd* pw = ::getpwnam(user.c_str());
    struct group* gr = ::getgrnam(group.c_str());
    if (!pw || !gr)
    {
        if (log) log->warning("istate", "socket ownership not applied for " + path + ": no such user '" + user + "' or group '" + group + "'");
        return false;
    }
    if (::chown(path.c_str(), pw->pw_uid, gr->gr_gid) != 0)
    {
        if (log) log->warning("istate", "cannot chown " + path + " to " + user + ":" + group + ": " + std::strerror(errno) + " — the socket call graph is NOT enforced");
        return false;
    }
    return true;
}

// ---- typed per-spoke hub services ----

/// @brief Typed per-spoke hub service bound to the istate core.
/// @tparam Service Generated `<X>Hub::Service` type.
/// @tparam SpokeFrame Typed spoke frame.
/// @tparam HubFrame Typed hub frame.
template <typename Service, typename SpokeFrame, typename HubFrame> class TypedHub : public HubServiceBase<Service, SpokeFrame, HubFrame>
{
  public:
    /// @brief Construct a hub for @p daemon wiring ingest into the istate core.
    /// @brief Construct a hub for @p daemon wiring ingest into the istate core.
    /// @param core istate core the hub ingests into.
    /// @param daemon Spoke identity this hub accepts.
    TypedHub(IstateCore& core, std::string daemon) : HubServiceBase<Service, SpokeFrame, HubFrame>(daemon, INSTR_VERSION), core_(core)
    {
        this->set_ingest([this, &core](const GenericSpokeMsg& m) { core.on_spoke_msg(m); });
        // Record the handshake in the orchestrator: it owns spoke state, and a
        // schema mismatch has to raise an alarm rather than being refused in
        // silence (§3.1, §11).
        this->set_registration_fn([&core](const common::RegistrationRequest& req, bool accepted) { core.on_spoke_registration(req, accepted); });
        this->set_heartbeat_fn([&core, daemon](const common::Heartbeat& hb) { core.on_spoke_heartbeat(daemon, hb); });
        // A spoke holding its channel open is Ready (even one that never sends
        // data — ota, backup, alarms, logmanager); when the channel ends it is
        // no longer attached and is marked Stopped until it re-registers.
        this->set_channel_fn([&core, daemon](bool opened) {
            if (opened)
                core.orchestrator().mark_ready(daemon);
            else
                core.orchestrator().mark_stopped(daemon);
        });
    }
    // Forward hub frames to this spoke's open channel.
    /// @brief Forward a hub message to this spoke's open channel.
    /// @param m Hub message to relay.
    /// @return True when queued.
    bool forward(const GenericHubMsg& m)
    {
        return open_ ? (this->push(m), true) : false;
    }
    /// @brief Record whether the spoke channel is open.
    /// @param v True when the channel opens.
    void set_open(bool v)
    {
        open_ = v;
    }

  protected:
    IstateCore& core_;
    std::atomic<bool> open_{false};
};

// Macro-free explicit conversions per daemon (typed, compile-checked).

class MonitorHubImpl : public TypedHub<monitord::MonitorHub::Service, monitord::MonitorSpokeFrame, monitord::MonitorHubFrame>
{
  public:
    using TypedHub::TypedHub;
    /// @brief Convert a typed monitord spoke frame into the generic transport message.
    /// @param f Typed spoke frame to convert.
    /// @return The generic transport message.
    GenericSpokeMsg to_generic(const monitord::MonitorSpokeFrame& f) override
    {
        GenericSpokeMsg m;
        m.daemon = "monitord";
        if (f.has_sample())
        {
            m.type = "sample";
            JValue o = JValue::object();
            o.set("metric", JValue(f.sample().metric()));
            o.set("value", JValue(f.sample().value()));
            o.set("unit", JValue(f.sample().unit()));
            o.set("resource_class", JValue(f.sample().resource_class()));
            JValue tags = JValue::object();
            for (const auto& kv : f.sample().tags()) tags.set(kv.first, JValue(kv.second));
            o.set("tags", tags);
            o.set("mono_ns", JValue(double(f.sample().ts().mono_ns())));
            m.payload_json = o.dump();
            m.ts = f.sample().ts();
        }
        else if (f.has_wear())
        {
            m.type = "wear";
            JValue o = JValue::object();
            o.set("device", JValue(f.wear().device()));
            o.set("wear_pct", JValue(f.wear().wear_pct()));
            o.set("remaining_days", JValue(double(f.wear().remaining_days())));
            m.payload_json = o.dump();
        }
        else if (f.has_ack())
        {
            m.type = "ack";
            m.payload_json = "null";
            core_.on_spoke_ack("monitord", f.ack());
        }
        else if (f.has_pong())
        {
            m.type = "pong";
            m.payload_json = "{\"nonce\":" + std::to_string(f.pong().nonce()) + "}";
        }
        else if (f.has_config_request())
        {
            m.type = "config_request";
            m.payload_json = "{}";
        }
        else if (f.has_config_ack())
        {
            m.type = "config_ack";
            JValue o = JValue::object();
            o.set("revision", JValue(double(f.config_ack().revision())));
            o.set("applied", JValue(f.config_ack().applied()));
            o.set("reason", JValue(f.config_ack().reason()));
            m.payload_json = o.dump();
        }
        else if (!f.status_json().empty())
        {
            m.type = "status";
            m.payload_json = f.status_json();
        }
        return m;
    }
    /// @brief Apply a generic hub message onto a typed monitord hub frame.
    /// @param f Typed hub frame to fill.
    /// @param m Generic hub message.
    /// @return None.
    void apply(monitord::MonitorHubFrame& f, const GenericHubMsg& m) override
    {
        if (m.has_command) *f.mutable_command() = m.command;
        if (m.has_backpressure) *f.mutable_backpressure() = m.backpressure;
        if (m.has_relay) *f.mutable_relay() = m.relay;
        if (m.has_time_sync) *f.mutable_time_sync() = m.time_sync;
        if (m.has_config) *f.mutable_config() = m.config;
    }
};

// The remaining eight spokes share the identical shape; conversions differ
// only in payload field names. Implemented explicitly per daemon.

class NetworkHubImpl : public TypedHub<networkd::NetworkHub::Service, networkd::NetworkSpokeFrame, networkd::NetworkHubFrame>
{
  public:
    using TypedHub::TypedHub;
    /// @brief Convert a typed networkd spoke frame into the generic transport message.
    /// @param f Typed spoke frame to convert.
    /// @return The generic transport message.
    GenericSpokeMsg to_generic(const networkd::NetworkSpokeFrame& f) override
    {
        GenericSpokeMsg m;
        m.daemon = "networkd";
        if (f.has_event())
        {
            m.type = "network_event";
            m.payload_json = f.event().detail_json().empty() ? "{}" : f.event().detail_json();
            m.ts = f.event().ts();
        }
        else if (f.has_ack())
        {
            m.type = "ack";
            core_.on_spoke_ack("networkd", f.ack());
        }
        else if (f.has_pong())
        {
            m.type = "pong";
            m.payload_json = "{\"nonce\":" + std::to_string(f.pong().nonce()) + "}";
        }
        else if (f.has_config_request())
        {
            m.type = "config_request";
            m.payload_json = "{}";
        }
        else if (f.has_config_ack())
        {
            m.type = "config_ack";
            JValue o = JValue::object();
            o.set("revision", JValue(double(f.config_ack().revision())));
            o.set("applied", JValue(f.config_ack().applied()));
            o.set("reason", JValue(f.config_ack().reason()));
            m.payload_json = o.dump();
        }
        else if (!f.status_json().empty())
        {
            m.type = "status";
            m.payload_json = f.status_json();
        }
        return m;
    }
    /// @brief Apply a generic hub message onto a typed networkd hub frame.
    /// @param f Typed hub frame to fill.
    /// @param m Generic hub message.
    /// @return None.
    void apply(networkd::NetworkHubFrame& f, const GenericHubMsg& m) override
    {
        if (m.has_command) *f.mutable_command() = m.command;
        if (m.has_backpressure) *f.mutable_backpressure() = m.backpressure;
        if (m.has_relay) *f.mutable_relay() = m.relay;
        if (m.has_time_sync) *f.mutable_time_sync() = m.time_sync;
        if (m.has_config) *f.mutable_config() = m.config;
    }
};

class HardwareHubImpl : public TypedHub<hardware::HardwareHub::Service, hardware::HardwareSpokeFrame, hardware::HardwareHubFrame>
{
  public:
    using TypedHub::TypedHub;
    /// @brief Convert a typed hardware spoke frame into the generic transport message.
    /// @param f Typed spoke frame to convert.
    /// @return The generic transport message.
    GenericSpokeMsg to_generic(const hardware::HardwareSpokeFrame& f) override
    {
        GenericSpokeMsg m;
        m.daemon = "hardware";
        if (f.has_result())
        {
            m.type = "health_result";
            JValue o = JValue::object();
            o.set("device", JValue(f.result().device()));
            o.set("check", JValue(f.result().check()));
            o.set("state", JValue(common::HealthState_Name(f.result().state())));
            o.set("detail", JValue(f.result().detail()));
            m.payload_json = o.dump();
            m.ts = f.result().ts();
        }
        else if (f.has_ack())
        {
            m.type = "ack";
            core_.on_spoke_ack("hardware", f.ack());
        }
        else if (f.has_pong())
        {
            m.type = "pong";
            m.payload_json = "{\"nonce\":" + std::to_string(f.pong().nonce()) + "}";
        }
        else if (f.has_config_request())
        {
            m.type = "config_request";
            m.payload_json = "{}";
        }
        else if (f.has_config_ack())
        {
            m.type = "config_ack";
            JValue o = JValue::object();
            o.set("revision", JValue(double(f.config_ack().revision())));
            o.set("applied", JValue(f.config_ack().applied()));
            o.set("reason", JValue(f.config_ack().reason()));
            m.payload_json = o.dump();
        }
        else if (!f.status_json().empty())
        {
            m.type = "status";
            m.payload_json = f.status_json();
        }
        return m;
    }
    /// @brief Apply a generic hub message onto a typed hardware hub frame.
    /// @param f Typed hub frame to fill.
    /// @param m Generic hub message.
    /// @return None.
    void apply(hardware::HardwareHubFrame& f, const GenericHubMsg& m) override
    {
        if (m.has_command) *f.mutable_command() = m.command;
        if (m.has_backpressure) *f.mutable_backpressure() = m.backpressure;
        if (m.has_relay) *f.mutable_relay() = m.relay;
        if (m.has_time_sync) *f.mutable_time_sync() = m.time_sync;
        if (m.has_config) *f.mutable_config() = m.config;
    }
};

class FaultHubImpl : public TypedHub<faults::FaultHub::Service, faults::FaultSpokeFrame, faults::FaultHubFrame>
{
  public:
    using TypedHub::TypedHub;
    /// @brief Convert a typed faults spoke frame into the generic transport message.
    /// @param f Typed spoke frame to convert.
    /// @return The generic transport message.
    GenericSpokeMsg to_generic(const faults::FaultSpokeFrame& f) override
    {
        GenericSpokeMsg m;
        m.daemon = "faults";
        if (f.has_event())
        {
            m.type = "fault";
            JValue o = JValue::object();
            o.set("fault_id", JValue(double(f.event().fault_id())));
            o.set("rule", JValue(f.event().rule()));
            o.set("severity", JValue(double(f.event().severity())));
            o.set("raw_line", JValue(f.event().raw_line()));
            o.set("occurrences", JValue(double(f.event().occurrences())));
            o.set("device_key", JValue(f.event().device_key()));
            o.set("x733_type", JValue(f.event().x733_type()));
            o.set("backfill", JValue(f.event().backfill()));
            o.set("mono_ns", JValue(double(f.event().ts().mono_ns())));
            m.payload_json = o.dump();
            m.ts = f.event().ts();
        }
        else if (f.has_ack())
        {
            m.type = "ack";
            core_.on_spoke_ack("faults", f.ack());
        }
        else if (f.has_pong())
        {
            m.type = "pong";
            m.payload_json = "{\"nonce\":" + std::to_string(f.pong().nonce()) + "}";
        }
        else if (f.has_config_request())
        {
            m.type = "config_request";
            m.payload_json = "{}";
        }
        else if (f.has_config_ack())
        {
            m.type = "config_ack";
            JValue o = JValue::object();
            o.set("revision", JValue(double(f.config_ack().revision())));
            o.set("applied", JValue(f.config_ack().applied()));
            o.set("reason", JValue(f.config_ack().reason()));
            m.payload_json = o.dump();
        }
        else if (!f.status_json().empty())
        {
            m.type = "status";
            m.payload_json = f.status_json();
        }
        return m;
    }
    /// @brief Apply a generic hub message onto a typed faults hub frame.
    /// @param f Typed hub frame to fill.
    /// @param m Generic hub message.
    /// @return None.
    void apply(faults::FaultHubFrame& f, const GenericHubMsg& m) override
    {
        if (m.has_command) *f.mutable_command() = m.command;
        if (m.has_backpressure) *f.mutable_backpressure() = m.backpressure;
        if (m.has_relay) *f.mutable_relay() = m.relay;
        if (m.has_time_sync) *f.mutable_time_sync() = m.time_sync;
        if (m.has_config) *f.mutable_config() = m.config;
    }
};

class AlarmHubImpl : public TypedHub<alarms::AlarmHub::Service, alarms::AlarmSpokeFrame, alarms::AlarmHubFrame>
{
  public:
    using TypedHub::TypedHub;
    /// @brief Convert a typed alarms spoke frame into the generic transport message.
    /// @param f Typed spoke frame to convert.
    /// @return The generic transport message.
    GenericSpokeMsg to_generic(const alarms::AlarmSpokeFrame& f) override
    {
        GenericSpokeMsg m;
        m.daemon = "alarms";
        if (f.has_event())
        {
            m.type = "alarm";
            JValue o = JValue::object();
            o.set("alarm_id", JValue(double(f.event().alarm_id())));
            o.set("action", JValue(f.event().action()));
            o.set("severity", JValue(double(f.event().severity())));
            o.set("owner", JValue(f.event().owner()));
            o.set("additional_text", JValue(f.event().additional_text()));
            o.set("count", JValue(double(f.event().count())));
            o.set("acknowledged", JValue(f.event().acknowledged()));
            o.set("needs_snapshot", JValue(f.event().needs_snapshot()));
            o.set("mono_ns", JValue(double(f.event().ts().mono_ns())));
            m.payload_json = o.dump();
            m.ts = f.event().ts();
        }
        else if (f.has_ack())
        {
            m.type = "ack";
            core_.on_spoke_ack("alarms", f.ack());
        }
        else if (f.has_pong())
        {
            m.type = "pong";
            m.payload_json = "{\"nonce\":" + std::to_string(f.pong().nonce()) + "}";
        }
        else if (f.has_config_request())
        {
            m.type = "config_request";
            m.payload_json = "{}";
        }
        else if (f.has_config_ack())
        {
            m.type = "config_ack";
            JValue o = JValue::object();
            o.set("revision", JValue(double(f.config_ack().revision())));
            o.set("applied", JValue(f.config_ack().applied()));
            o.set("reason", JValue(f.config_ack().reason()));
            m.payload_json = o.dump();
        }
        else if (!f.status_json().empty())
        {
            m.type = "status";
            m.payload_json = f.status_json();
        }
        return m;
    }
    /// @brief Apply a generic hub message onto a typed alarms hub frame.
    /// @param f Typed hub frame to fill.
    /// @param m Generic hub message.
    /// @return None.
    void apply(alarms::AlarmHubFrame& f, const GenericHubMsg& m) override
    {
        if (m.has_command) *f.mutable_command() = m.command;
        if (m.has_backpressure) *f.mutable_backpressure() = m.backpressure;
        if (m.has_relay) *f.mutable_relay() = m.relay;
        if (m.has_time_sync) *f.mutable_time_sync() = m.time_sync;
        if (m.has_config) *f.mutable_config() = m.config;
    }
};

class LogHubImpl : public TypedHub<logmanager::LogHub::Service, logmanager::LogSpokeFrame, logmanager::LogHubFrame>
{
  public:
    using TypedHub::TypedHub;
    /// @brief Convert a typed logmanager spoke frame into the generic transport message.
    /// @param f Typed spoke frame to convert.
    /// @return The generic transport message.
    GenericSpokeMsg to_generic(const logmanager::LogSpokeFrame& f) override
    {
        GenericSpokeMsg m;
        m.daemon = "logmanager";
        if (f.has_line())
        {
            m.type = "tail_line";
            JValue o = JValue::object();
            o.set("source", JValue(f.line().source()));
            o.set("level", JValue(double(f.line().level())));
            o.set("message", JValue(f.line().message()));
            o.set("mono_ns", JValue(double(f.line().ts().mono_ns())));
            m.payload_json = o.dump();
            m.ts = f.line().ts();
        }
        else if (f.has_bundle())
        {
            m.type = "bundle";
            JValue o = JValue::object();
            o.set("handle", JValue(f.bundle().handle()));
            o.set("meta", JValue(f.bundle().meta_json()));
            o.set("size", JValue(double(f.bundle().size_bytes())));
            o.set("sha256", JValue(f.bundle().sha256()));
            m.payload_json = o.dump();
        }
        else if (f.has_crash())
        {
            m.type = "crash";
            JValue o = JValue::object();
            o.set("daemon", JValue(f.crash().daemon()));
            o.set("coredump_handle", JValue(f.crash().coredump_handle()));
            o.set("tail_lines", JValue(double(f.crash().tail_lines())));
            m.payload_json = o.dump();
        }
        else if (f.has_ack())
        {
            m.type = "ack";
            core_.on_spoke_ack("logmanager", f.ack());
        }
        else if (f.has_pong())
        {
            m.type = "pong";
            m.payload_json = "{\"nonce\":" + std::to_string(f.pong().nonce()) + "}";
        }
        else if (f.has_config_request())
        {
            m.type = "config_request";
            m.payload_json = "{}";
        }
        else if (f.has_config_ack())
        {
            m.type = "config_ack";
            JValue o = JValue::object();
            o.set("revision", JValue(double(f.config_ack().revision())));
            o.set("applied", JValue(f.config_ack().applied()));
            o.set("reason", JValue(f.config_ack().reason()));
            m.payload_json = o.dump();
        }
        else if (!f.status_json().empty())
        {
            m.type = "status";
            m.payload_json = f.status_json();
        }
        return m;
    }
    /// @brief Apply a generic hub message onto a typed logmanager hub frame.
    /// @param f Typed hub frame to fill.
    /// @param m Generic hub message.
    /// @return None.
    void apply(logmanager::LogHubFrame& f, const GenericHubMsg& m) override
    {
        if (m.has_command) *f.mutable_command() = m.command;
        if (m.has_backpressure) *f.mutable_backpressure() = m.backpressure;
        if (m.has_relay) *f.mutable_relay() = m.relay;
        if (m.has_time_sync) *f.mutable_time_sync() = m.time_sync;
        if (m.has_config) *f.mutable_config() = m.config;
    }
};

class TelemetryHubImpl : public TypedHub<telemetry::TelemetryHub::Service, telemetry::TelemetrySpokeFrame, telemetry::TelemetryHubFrame>
{
  public:
    using TypedHub::TypedHub;
    /// @brief Convert a typed telemetry spoke frame into the generic transport message.
    /// @param f Typed spoke frame to convert.
    /// @return The generic transport message.
    GenericSpokeMsg to_generic(const telemetry::TelemetrySpokeFrame& f) override
    {
        GenericSpokeMsg m;
        m.daemon = "telemetry";
        if (f.has_batch())
        {
            m.type = "batch";
            JValue o = JValue::object();
            // Full records, not just a count: this payload is what the
            // StreamDeviceData bridge maps onto the HQ telemetry frame, so
            // dropping the samples here would make device→HQ telemetry a
            // summary-only feed (task 009, H6).
            JValue recs = JValue::array();
            for (const auto& r : f.batch().records())
            {
                JValue rec = JValue::object();
                rec.set("metric", JValue(r.metric()));
                rec.set("value", JValue(r.value()));
                rec.set("unit", JValue(r.unit()));
                JValue tags = JValue::object();
                for (const auto& kv : r.tags()) tags.set(kv.first, JValue(kv.second));
                rec.set("tags", tags);
                rec.set("window_start_mono_ns", JValue(double(r.window_start_mono_ns())));
                rec.set("window_end_mono_ns", JValue(double(r.window_end_mono_ns())));
                recs.push(rec);
            }
            o.set("records", recs);
            o.set("record_count", JValue(double(f.batch().records_size())));
            o.set("health_score", JValue(f.batch().health().score()));
            JValue factors = JValue::object();
            for (const auto& kv : f.batch().health().factors()) factors.set(kv.first, JValue(kv.second));
            o.set("health_factors", factors);
            o.set("firmware_version", JValue(f.batch().firmware_version()));
            o.set("config_schema_version", JValue(f.batch().config_schema_version()));
            o.set("hardware_revision", JValue(f.batch().hardware_revision()));
            o.set("device_serial", JValue(f.batch().device_serial()));
            o.set("mono_ns", JValue(double(f.batch().ts().mono_ns())));
            if (f.batch().ts().wall_valid()) o.set("wall_unix_ms", JValue(double(f.batch().ts().wall_unix_ns() / 1'000'000)));
            m.payload_json = o.dump();
            m.ts = f.batch().ts();
        }
        else if (f.has_ack())
        {
            m.type = "ack";
            core_.on_spoke_ack("telemetry", f.ack());
        }
        else if (f.has_pong())
        {
            m.type = "pong";
            m.payload_json = "{\"nonce\":" + std::to_string(f.pong().nonce()) + "}";
        }
        else if (f.has_config_request())
        {
            m.type = "config_request";
            m.payload_json = "{}";
        }
        else if (f.has_config_ack())
        {
            m.type = "config_ack";
            JValue o = JValue::object();
            o.set("revision", JValue(double(f.config_ack().revision())));
            o.set("applied", JValue(f.config_ack().applied()));
            o.set("reason", JValue(f.config_ack().reason()));
            m.payload_json = o.dump();
        }
        else if (!f.status_json().empty())
        {
            m.type = "status";
            m.payload_json = f.status_json();
        }
        return m;
    }
    /// @brief Apply a generic hub message onto a typed telemetry hub frame.
    /// @param f Typed hub frame to fill.
    /// @param m Generic hub message.
    /// @return None.
    void apply(telemetry::TelemetryHubFrame& f, const GenericHubMsg& m) override
    {
        if (m.has_command) *f.mutable_command() = m.command;
        if (m.has_backpressure) *f.mutable_backpressure() = m.backpressure;
        if (m.has_relay) *f.mutable_relay() = m.relay;
        if (m.has_time_sync) *f.mutable_time_sync() = m.time_sync;
        if (m.has_config) *f.mutable_config() = m.config;
    }
};

class OtaHubImpl : public TypedHub<ota::OtaHub::Service, ota::OtaSpokeFrame, ota::OtaHubFrame>
{
  public:
    using TypedHub::TypedHub;
    /// @brief Convert a typed ota spoke frame into the generic transport message.
    /// @param f Typed spoke frame to convert.
    /// @return The generic transport message.
    GenericSpokeMsg to_generic(const ota::OtaSpokeFrame& f) override
    {
        GenericSpokeMsg m;
        m.daemon = "ota";
        if (f.has_event())
        {
            m.type = "ota_event";
            JValue o = JValue::object();
            o.set("stage", JValue(f.event().stage()));
            o.set("progress", JValue(f.event().progress()));
            o.set("message", JValue(f.event().message()));
            o.set("from_version", JValue(f.event().from_version()));
            o.set("to_version", JValue(f.event().to_version()));
            m.payload_json = o.dump();
            m.ts = f.event().ts();
        }
        else if (f.has_ack())
        {
            m.type = "ack";
            core_.on_spoke_ack("ota", f.ack());
        }
        else if (f.has_pong())
        {
            m.type = "pong";
            m.payload_json = "{\"nonce\":" + std::to_string(f.pong().nonce()) + "}";
        }
        else if (f.has_config_request())
        {
            m.type = "config_request";
            m.payload_json = "{}";
        }
        else if (f.has_config_ack())
        {
            m.type = "config_ack";
            JValue o = JValue::object();
            o.set("revision", JValue(double(f.config_ack().revision())));
            o.set("applied", JValue(f.config_ack().applied()));
            o.set("reason", JValue(f.config_ack().reason()));
            m.payload_json = o.dump();
        }
        else if (!f.status_json().empty())
        {
            m.type = "status";
            m.payload_json = f.status_json();
        }
        return m;
    }
    /// @brief Apply a generic hub message onto a typed ota hub frame.
    /// @param f Typed hub frame to fill.
    /// @param m Generic hub message.
    /// @return None.
    void apply(ota::OtaHubFrame& f, const GenericHubMsg& m) override
    {
        if (m.has_command) *f.mutable_command() = m.command;
        if (m.has_backpressure) *f.mutable_backpressure() = m.backpressure;
        if (m.has_relay) *f.mutable_relay() = m.relay;
        if (m.has_time_sync) *f.mutable_time_sync() = m.time_sync;
        if (m.has_config) *f.mutable_config() = m.config;
    }
};

class BackupHubImpl : public TypedHub<backup::BackupHub::Service, backup::BackupSpokeFrame, backup::BackupHubFrame>
{
  public:
    using TypedHub::TypedHub;
    /// @brief Convert a typed backup spoke frame into the generic transport message.
    /// @param f Typed spoke frame to convert.
    /// @return The generic transport message.
    GenericSpokeMsg to_generic(const backup::BackupSpokeFrame& f) override
    {
        GenericSpokeMsg m;
        m.daemon = "backup";
        if (f.has_event())
        {
            m.type = "backup_event";
            JValue o = JValue::object();
            o.set("action", JValue(f.event().action()));
            o.set("archive", JValue(f.event().archive()));
            o.set("ok", JValue(f.event().ok()));
            o.set("error", JValue(f.event().error()));
            o.set("meta", JValue(f.event().meta_json()));
            m.payload_json = o.dump();
            m.ts = f.event().ts();
        }
        else if (f.has_ack())
        {
            m.type = "ack";
            core_.on_spoke_ack("backup", f.ack());
        }
        else if (f.has_pong())
        {
            m.type = "pong";
            m.payload_json = "{\"nonce\":" + std::to_string(f.pong().nonce()) + "}";
        }
        else if (f.has_config_request())
        {
            m.type = "config_request";
            m.payload_json = "{}";
        }
        else if (f.has_config_ack())
        {
            m.type = "config_ack";
            JValue o = JValue::object();
            o.set("revision", JValue(double(f.config_ack().revision())));
            o.set("applied", JValue(f.config_ack().applied()));
            o.set("reason", JValue(f.config_ack().reason()));
            m.payload_json = o.dump();
        }
        else if (!f.status_json().empty())
        {
            m.type = "status";
            m.payload_json = f.status_json();
        }
        return m;
    }
    /// @brief Apply a generic hub message onto a typed backup hub frame.
    /// @param f Typed hub frame to fill.
    /// @param m Generic hub message.
    /// @return None.
    void apply(backup::BackupHubFrame& f, const GenericHubMsg& m) override
    {
        if (m.has_command) *f.mutable_command() = m.command;
        if (m.has_backpressure) *f.mutable_backpressure() = m.backpressure;
        if (m.has_relay) *f.mutable_relay() = m.relay;
        if (m.has_time_sync) *f.mutable_time_sync() = m.time_sync;
        if (m.has_config) *f.mutable_config() = m.config;
    }
};

// ---- Configuration-facing API (§3.3: Configuration is architecturally
// identical to a spoke; every read/write is an istate call) ----

class ConfigurationApiImpl final : public istate::ConfigurationApi::Service
{
  public:
    /// @brief Construct the Configuration API service over the core.
    /// @param core istate core.
    explicit ConfigurationApiImpl(IstateCore& core) : core_(core)
    {
    }

    grpc::Status Heartbeat(grpc::ServerContext*, const common::Heartbeat* req, common::HeartbeatAck* reply) override
    {
        if (req->peer() != "configuration") return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "heartbeat peer must be configuration");
        core_.on_spoke_heartbeat("configuration", *req);
        reply->set_sequence(req->sequence());
        reply->set_mono_ns(core_.clock().mono_ns());
        return grpc::Status::OK;
    }

    grpc::Status GetPeerStatus(grpc::ServerContext*, const istate::ListSpokesRequest*, common::PeerStatusList* reply) override
    {
        const auto now = core_.clock().mono_ns();
        // Staleness window = the heartbeat failure threshold (§3.1), not a
        // compile-time constant, so a reconfigured cadence stays coherent.
        const uint64_t window_ns = uint64_t(core_.options().liveness_hang_timeout_s * 1e9);
        const auto disabled = core_.options().disabled_spokes;
        for (const char* name : {"networkd", "monitord", "hardware", "faults", "alarms", "logmanager", "telemetry", "ota", "backup", "configuration", "hq"})
        {
            // T-P00c: a spoke the product does not run is not a peer.
            if (std::find(disabled.begin(), disabled.end(), std::string(name)) != disabled.end()) continue;
            auto* p = reply->add_peers();
            p->set_peer(name);
            p->set_kind(std::string(name) == "configuration" ? common::PEER_CONFIGURATION : std::string(name) == "hq" ? common::PEER_HQ : common::PEER_SPOKE);
            // The last thing a peer said counts, not only its heartbeat: a
            // spoke streaming samples every second is connected even while its
            // idle heartbeat timer happens to lose the race against traffic.
            auto last = core_.last_heartbeat_mono_ns(name);
            if (std::string(name) != "configuration" && std::string(name) != "hq")
            {
                auto sp = core_.orchestrator().spoke(name);
                if (sp.ok()) last = std::max(last, (*sp)->last_seen_mono);
            }
            p->set_last_mono_ns(last);
            p->set_last_sequence(core_.last_heartbeat_sequence(name));
            bool recent = last != 0 && now >= last && now - last <= window_ns;
            if (std::string(name) == "hq" && core_.hq_session().state() == istate::HqSession::State::Connected) recent = true;
            p->set_connected(recent);
            p->set_operational(recent);
            p->set_state(recent ? "operational" : "unresponsive");
        }
        return grpc::Status::OK;
    }

    grpc::Status ListOperations(grpc::ServerContext*, const istate::ListSpokesRequest*, common::OperationDescriptorList* reply) override
    {
        for (const auto& entry : operation_catalog())
            for (const auto* spec : entry.table.all())
            {
                auto* op = reply->add_operations();
                op->set_daemon(entry.daemon);
                op->set_op(spec->op);
                op->set_description(spec->description);
                op->set_authorization(spec->op == "factory-reset" ? "local-only" : "configuration-or-hq");
                for (const auto& arg : spec->args)
                    if (arg.required) op->add_required_args(arg.name);
            }
        return grpc::Status::OK;
    }

    grpc::Status Control(grpc::ServerContext*, const common::ControlRequest* req, common::ControlReply* reply) override
    {
        reply->set_request_id(req->request_id());
        reply->set_actor(req->actor());
        if (!control_allowed(req->actor(), req->op()))
        {
            reply->set_ok(false);
            reply->set_code("permission-denied");
            reply->set_message("operation is not permitted for actor " + req->actor());
            return grpc::Status::OK;
        }
        common::Command cmd;
        cmd.set_id(req->request_id());
        cmd.set_op(req->op());
        cmd.set_json_args(req->json_args());
        cmd.set_issued_by(req->actor());
        auto fut = core_.relay_command(req->daemon(), cmd);
        const auto deadline = req->deadline_ms() == 0 ? 5000 : std::min(req->deadline_ms(), 30000u);
        if (fut.wait_for(std::chrono::milliseconds(deadline)) != std::future_status::ready)
        {
            reply->set_ok(false);
            reply->set_code("deadline-exceeded");
            reply->set_message("daemon " + req->daemon() + " did not respond");
            return grpc::Status::OK;
        }
        auto parsed = json_parse(fut.get());
        if (!parsed.ok())
        {
            reply->set_ok(false);
            reply->set_code("invalid-response");
            reply->set_message(parsed.error.message);
            return grpc::Status::OK;
        }
        reply->set_ok((*parsed).get_bool("ok"));
        if (const auto* error = (*parsed).find("error"))
        {
            reply->set_code(error->get_string("code"));
            reply->set_message(error->get_string("message"));
        }
        if (const auto* data = (*parsed).find("data")) reply->set_json_payload(data->dump());
        core_.audit().append(req->actor(), "peer-control", req->daemon() + "." + req->op(), req->json_args(), core_.clock());
        core_.audit().persist();
        return grpc::Status::OK;
    }

    /// @brief Configuration/Application API: system info for the peer.
    /// @param reply Receives the system info.
    /// @return gRPC status.
    grpc::Status GetSystemInfo(grpc::ServerContext*, const istate::SystemInfoRequest*, istate::SystemInfo* reply) override
    {
        auto j = json_parse(core_.system_info_json());
        if (!j.ok()) return grpc::Status(grpc::StatusCode::INTERNAL, j.error.message);
        reply->set_hostname((*j).get_string("hostname"));
        reply->set_serial((*j).get_string("serial"));
        reply->set_hw_revision((*j).get_string("hw_revision"));
        reply->set_board_variant((*j).get_string("board_variant"));
        reply->set_firmware_version((*j).get_string("firmware_version"));
        reply->set_suite_version((*j).get_string("suite_version"));
        reply->set_config_schema_version((*j).get_string("config_schema_version"));
        reply->set_istate_state((*j).get_string("istate_state"));
        reply->set_provisioning_state((*j).get_string("provisioning_state"));
        reply->set_boot_id((*j).get_string("boot_id"));
        reply->set_boot_count(uint32_t((*j).get_int("boot_count")));
        reply->set_clean_shutdown((*j).get_bool("clean_shutdown"));
        return grpc::Status::OK;
    }

    grpc::Status GetConfig(grpc::ServerContext*, const istate::GetConfigRequest* req, istate::ConfigSnapshot* reply) override
    {
        auto doc = core_.config_service().get(req->daemon());
        if (!doc.ok()) return grpc::Status(grpc::StatusCode::NOT_FOUND, doc.error.str());
        reply->set_daemon(req->daemon());
        reply->set_yaml((*doc).to_yaml());
        for (const auto& kv : (*doc).origins()) (*reply->mutable_origins())[kv.first] = origin_name(kv.second);
        reply->set_schema_version(core_.pst().schema_version());
        return grpc::Status::OK;
    }

    /// @brief Map a proto origin enum to the domain enum.
    /// @param o Proto origin.
    /// @return The domain origin.
    static instr::Origin origin_from_proto(common::Origin o)
    {
        switch (o)
        {
        case common::ORIGIN_DEFAULT: return instr::Origin::Default;
        case common::ORIGIN_APP: return instr::Origin::App;
        case common::ORIGIN_LOCAL: return instr::Origin::Local;
        case common::ORIGIN_HQ: return instr::Origin::Hq;
        // protobuf emits INT_MIN/INT_MAX sentinels into every enum; they are
        // never valid values on the wire.
        default: break;
        }
        return instr::Origin::Default;
    }

    /// @brief Configuration API: merge values by origin rules.
    /// @param req Set request (daemon, YAML, origin, force).
    /// @param reply Receives rejected paths and the error text.
    /// @return gRPC status.
    grpc::Status SetConfig(grpc::ServerContext*, const istate::SetConfigRequest* req, istate::SetConfigReply* reply) override
    {
        auto r = core_.config_service().set(req->daemon(), req->yaml(), origin_from_proto(req->origin()), req->force());
        reply->set_ok(r.ok);
        if (!r.ok) reply->set_error(r.error);
        for (const auto& p : r.rejected) reply->add_rejected_paths(p);
        if (r.ok)
        {
            core_.audit().append(req->actor(), "configuration-ui", "config_set", "{\"daemon\":\"" + req->daemon() + "\"}", core_.clock());
            core_.audit().persist();
            core_.timeline().append("config_change", req->actor(), "{\"daemon\":\"" + req->daemon() + "\"}", core_.clock());
        }
        return grpc::Status::OK;
    }

    /// @brief Configuration API: list managed spokes and their state.
    /// @param reply Receives the spoke states.
    /// @return gRPC status.
    grpc::Status ListSpokes(grpc::ServerContext*, const istate::ListSpokesRequest*, istate::SpokeStatusList* reply) override
    {
        auto j = json_parse(core_.orchestrator().status_json());
        if (!j.ok()) return grpc::Status(grpc::StatusCode::INTERNAL, j.error.message);
        for (const auto& item : (*j).items())
        {
            auto* s = reply->add_spokes();
            s->set_name(item.get_string("name"));
            s->set_state(item.get_string("state"));
            s->set_live(item.get_bool("live"));
            s->set_build_version(item.get_string("build_version"));
            s->set_proto_version(uint32_t(item.get_int("proto_version")));
        }
        return grpc::Status::OK;
    }

    /// @brief Configuration API: start/stop/restart a spoke unit.
    /// @param req Control request (unit, action).
    /// @param reply Receives the outcome ack.
    /// @return gRPC status.
    grpc::Status SpokeControl(grpc::ServerContext*, const istate::SpokeControlRequest* req, common::Ack* reply) override
    {
        auto info = core_.orchestrator().spoke(req->daemon());
        if (!info.ok()) return grpc::Status(grpc::StatusCode::NOT_FOUND, info.error.str());
        const std::string& action = req->action();
        Error e = Error::none();
        if (action == "start")
            e = core_.platform().unit_start((*info)->unit);
        else if (action == "stop")
            e = core_.platform().unit_stop((*info)->unit);
        else if (action == "restart")
            e = core_.platform().unit_restart((*info)->unit);
        else
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "action must be start|stop|restart");
        if (!e.ok())
        {
            // A failed unit operation is not a success: report the reason so
            // the caller (Configuration) can show it instead of a green ack.
            reply->set_ok(false);
            reply->set_message(e.str());
            return grpc::Status::OK;
        }
        reply->set_ok(true);
        core_.timeline().append("restart", req->action(), "{\"daemon\":\"" + req->daemon() + "\"}", core_.clock());
        return grpc::Status::OK;
    }

    /// @brief Configuration API: system or factory reset (explicitly gated).
    /// @param req Reset request (kind, confirmation).
    /// @param reply Receives the outcome ack.
    /// @return gRPC status.
    grpc::Status Reset(grpc::ServerContext*, const istate::ResetRequest* req, common::Ack* reply) override
    {
        if (!req->factory() && req->confirmation() != "SYSTEM-RESET")
        {
            // A system reset wipes system/ and state/: like the ctrl table, it
            // requires an explicit confirmation rather than a bare RPC.
            reply->set_ok(false);
            reply->set_message("system reset requires confirmation SYSTEM-RESET");
            return grpc::Status::OK;
        }
        Result<bool> r = req->factory() ? core_.factory_reset(req->actor(), req->confirmation()) : core_.system_reset(req->actor());
        reply->set_ok(r.ok());
        if (!r.ok()) reply->set_message(r.error.str());
        return grpc::Status::OK;
    }

    /// @brief Configuration API: stream timeline events matching @p req.
    /// @param req Event filter (since sequence).
    /// @param writer Stream of timeline events.
    /// @return gRPC status when the stream ends.
    grpc::Status StreamEvents(grpc::ServerContext* /*ctx*/, const istate::EventFilter* req, grpc::ServerWriter<istate::TimelineEvent>* writer) override
    {
        // Ordered per-device event stream (§7.1).
        for (const auto& ev : core_.timeline().events())
        {
            if (ev.seq <= req->since_seq()) continue;
            if (!req->kinds().empty())
            {
                bool match = false;
                for (const auto& k : req->kinds()) match |= (k == ev.kind);
                if (!match) continue;
            }
            istate::TimelineEvent out;
            out.set_seq(ev.seq);
            out.set_kind(ev.kind);
            out.set_actor(ev.actor);
            out.set_detail_json(ev.detail_json);
            transport::set_ts(out.mutable_ts(), ev.ts);
            if (!writer->Write(out)) break;
        }
        return grpc::Status::OK;
    }

    /// @brief Configuration API: live log tail to the peer.
    /// @param writer Stream of log lines.
    /// @return gRPC status when the stream ends.
    grpc::Status StreamLogs(grpc::ServerContext*, const istate::TailSpec*, grpc::ServerWriter<logmanager::TailLine>* writer) override
    {
        // Fans out the live tail (subscribed via TailFanout; this stream receives
        // lines while the RPC is open).
        int sub = core_.tail_fanout().subscribe([&writer](const std::string& json_line) {
            auto j = json_parse(json_line);
            if (!j.ok()) return;
            logmanager::TailLine line;
            line.set_source((*j).get_string("source"));
            line.set_message((*j).get_string("message"));
            line.mutable_ts()->set_mono_ns(uint64_t((*j).get_number("mono_ns")));
            writer->Write(line); // best-effort; closes on client disconnect
        });
        // Keep the stream open until the client goes away.
        // Simple bounded hold: the fanout delivers via Write above.
        while (true)
        {
            struct timespec ts
            {
                0, 200 * 1000 * 1000
            };
            nanosleep(&ts, nullptr);
            if (!writer->Write(logmanager::TailLine{})) break; // heartbeat / disconnect check
        }
        core_.tail_fanout().unsubscribe(sub);
        return grpc::Status::OK;
    }

    /// @brief Configuration API: last computed health score.
    /// @param reply Receives the score and its factors.
    /// @return gRPC status.
    grpc::Status GetHealthScore(grpc::ServerContext*, const istate::HealthScoreRequest*, istate::HealthScoreReply* reply) override
    {
        // Health comes from the telemetry spoke's last computed score via relay.
        auto fut = core_.relay_command("telemetry", []() {
            common::Command c;
            c.set_op("health-score");
            c.set_json_args("{}");
            c.set_issued_by("istate");
            return c;
        }());
        if (fut.wait_for(std::chrono::seconds(3)) != std::future_status::ready) { return grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED, "telemetry spoke not responsive"); }
        auto j = json_parse(fut.get());
        if (!j.ok()) return grpc::Status(grpc::StatusCode::INTERNAL, j.error.message);
        if (const JValue* d = (*j).find("data"))
        {
            reply->set_score(d->find("score") ? d->find("score")->as_number() : 0);
            if (const JValue* f2 = d->find("factors"))
                for (const auto& kv : f2->members()) (*reply->mutable_factors())[kv.first] = kv.second.as_number();
        }
        return grpc::Status::OK;
    }

    /// @brief Configuration API: provisioning/enrollment state.
    /// @param reply Receives the state.
    /// @return gRPC status.
    grpc::Status GetEnrollmentStatus(grpc::ServerContext*, const istate::EnrollmentRequest*, istate::EnrollmentStatus* reply) override
    {
        reply->set_state(core_.provisioner().state_name(core_.provisioner().state()));
        reply->set_hostname(core_.provisioner().identity().hostname);
        reply->set_pubkey_b64(core_.provisioner().identity().pubkey_b64());
        auto tun = core_.pst().read_protected("system/networkd/wg-peer.yaml");
        reply->set_tunnel_up(core_.platform().hq_reachable());
        if (tun.ok())
        {
            auto j = json_parse(*tun);
            if (j.ok()) reply->set_hq_endpoint((*j).get_string("hq_endpoint"));
        }
        return grpc::Status::OK;
    }

    /// @brief Configuration API: rotate the tunnel key and re-enroll.
    /// @param req Rotate request.
    /// @param reply Receives the outcome ack.
    /// @return gRPC status.
    grpc::Status RotateKey(grpc::ServerContext*, const istate::RotateKeyRequest* req, common::Ack* reply) override
    {
        // Key rotation without a site visit (§6.2): regenerate and re-enroll
        // through the real HQ enrollment path.
        auto r = core_.rotate_tunnel_key();
        reply->set_ok(r.ok());
        if (!r.ok())
            reply->set_message(r.error.str());
        else
        {
            core_.audit().append(req->actor(), "hq", "key_rotation", "{}", core_.clock());
            core_.audit().persist();
        }
        return grpc::Status::OK;
    }

    /// @brief Configuration API: relay a command to a spoke, correlated to its ack.
    /// @param req Relay request (daemon, op, args).
    /// @param reply Receives the spoke's ack.
    /// @return gRPC status.
    grpc::Status RelayCommand(grpc::ServerContext*, const istate::RelayRequest* req, common::Ack* reply) override
    {
        // Full-coverage pass-through to a spoke (Configuration → spoke via istate).
        // Authorization is enforced here too: the matrix denies HQ destructive
        // spoke operations, and a relayed command must not be a back door
        // around control_allowed() (which the Control() path checks).
        const std::string actor = req->command().issued_by().empty() ? std::string("configuration") : req->command().issued_by();
        if (!control_allowed(actor, req->command().op()))
        {
            reply->set_id(req->command().id());
            reply->set_ok(false);
            reply->set_code("permission-denied");
            reply->set_message("operation is not permitted for actor " + actor);
            return grpc::Status::OK;
        }
        auto fut = core_.relay_command(req->daemon(), req->command());
        if (fut.wait_for(std::chrono::seconds(5)) != std::future_status::ready) return grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED, "spoke " + req->daemon() + " not responsive");
        auto j = json_parse(fut.get());
        if (!j.ok()) return grpc::Status(grpc::StatusCode::INTERNAL, j.error.message);
        reply->set_id(req->command().id());
        if (const JValue* ok = (*j).find("ok")) reply->set_ok(ok->as_bool());
        if (const JValue* e = (*j).find("error"))
        {
            if (const JValue* c = e->find("code")) reply->set_code(c->as_string());
            if (const JValue* m = e->find("message")) reply->set_message(m->as_string());
        }
        if (const JValue* d = (*j).find("data")) reply->set_json_payload(d->dump());
        return grpc::Status::OK;
    }

    /// @brief Configuration API: per-consumer budget usage.
    /// @param reply Receives the budget report.
    /// @return gRPC status.
    grpc::Status Budgets(grpc::ServerContext*, const istate::BudgetsRequest*, istate::BudgetsReply* reply) override
    {
        auto j = json_parse(core_.budgets_json());
        if (!j.ok()) return grpc::Status(grpc::StatusCode::INTERNAL, j.error.message);
        for (const auto& item : (*j).items())
        {
            auto* b = reply->add_budgets();
            b->set_consumer(item.get_string("consumer"));
            b->set_limit_bytes(uint64_t(item.get_number("limit_bytes")));
            b->set_used_bytes(uint64_t(item.get_number("used_bytes")));
            b->set_warning(item.get_bool("warning"));
        }
        return grpc::Status::OK;
    }

    /// @brief Map a spool priority to the drain/fanout class vocabulary.
    /// @param p Spool eviction class.
    /// @return Class string (telemetry/fault/alarm/log_ref/event).
    static const char* spool_class(SpoolPriority p)
    {
        switch (p)
        {
        case SpoolPriority::Telemetry: return "telemetry";
        case SpoolPriority::LogRef: return "log_ref";
        case SpoolPriority::Fault: return "fault";
        case SpoolPriority::Alarm: return "alarm";
        case SpoolPriority::Event: return "event";
        }
        return "event";
    }

    /// @brief Configuration bridge: stream spooled northbound data (task 009, H6).
    ///
    /// Replay a bounded non-destructive snapshot (records newer than
    /// since_mono_ns), then follow the live DataFanout until the client goes
    /// away. The subscribe-before-replay ordering plus a snapshot key set
    /// keeps the boundary gap-free and duplicate-free without a global record
    /// sequence.
    /// @param ctx Server context (cancellation checks the live loop).
    /// @param req Class filter + replay watermark.
    /// @param writer Stream of relayed records.
    /// @return gRPC status when the stream ends.
    grpc::Status StreamDeviceData(grpc::ServerContext* ctx, const istate::DataStreamSpec* req, grpc::ServerWriter<common::RelayedData>* writer) override
    {
        std::set<std::string> classes;
        for (const auto& c : req->classes()) classes.insert(c);
        auto wanted = [&](const std::string& cls) { return classes.empty() || classes.count(cls) != 0; };
        const uint64_t since = req->since_mono_ns();

        // Live buffering: subscribe first so records arriving during the
        // replay snapshot are queued instead of lost.
        std::mutex pending_mu;
        std::deque<common::RelayedData> pending;
        static constexpr size_t kMaxPending = 2048;
        auto sub = core_.data_fanout().subscribe([&](const std::string& cls, const std::string& payload, uint64_t mono_ns) {
            if (!wanted(cls)) return;
            common::RelayedData rec;
            rec.set_source_daemon("istate");
            rec.set_type(cls);
            rec.set_payload_json(payload);
            rec.mutable_ts()->set_mono_ns(mono_ns);
            std::lock_guard<std::mutex> lk(pending_mu);
            if (pending.size() >= kMaxPending) pending.pop_front(); // oldest first, mirror spool drop policy
            pending.push_back(std::move(rec));
        });

        auto write_record = [&writer](const common::RelayedData& rec) { return writer->Write(rec); };

        // Replay: bounded snapshot, filtered by watermark and class.
        static constexpr size_t kReplayMax = 512;
        std::set<std::string> replayed_keys; // dedup for records buffered during the replay window
        for (const auto& e : core_.northbound_spool().peek(kReplayMax))
        {
            const char* cls = spool_class(e.priority);
            if (e.mono_ns <= since || !wanted(cls)) continue;
            common::RelayedData rec;
            rec.set_source_daemon("istate");
            rec.set_type(cls);
            rec.set_payload_json(e.payload);
            rec.mutable_ts()->set_mono_ns(e.mono_ns);
            if (!write_record(rec))
            {
                core_.data_fanout().unsubscribe(sub);
                return grpc::Status::OK;
            }
            // Dedup key: same class+time+payload may already sit in the live
            // buffer if it was published between subscribe and the peek.
            replayed_keys.insert(std::string(cls) + "|" + std::to_string(e.mono_ns) + "|" + std::to_string(std::hash<std::string>{}(e.payload)));
        }

        // Drain the records buffered during the replay, skipping replayed ones.
        auto drain_pending = [&]() {
            std::deque<common::RelayedData> batch;
            {
                std::lock_guard<std::mutex> lk(pending_mu);
                batch.swap(pending);
            }
            for (auto& rec : batch)
            {
                const std::string key = rec.type() + "|" + std::to_string(rec.ts().mono_ns()) + "|" + std::to_string(std::hash<std::string>{}(rec.payload_json()));
                if (replayed_keys.count(key)) continue;
                if (!write_record(rec)) return false;
            }
            return true;
        };
        if (!drain_pending())
        {
            core_.data_fanout().unsubscribe(sub);
            return grpc::Status::OK;
        }

        // Live loop: forward fanout records until the client goes away.
        while (!ctx->IsCancelled())
        {
            if (!drain_pending()) break;
            struct timespec ts
            {
                0, 100 * 1000 * 1000
            };
            nanosleep(&ts, nullptr);
        }
        core_.data_fanout().unsubscribe(sub);
        return grpc::Status::OK;
    }

  private:
    IstateCore& core_;
};

// ---- Application-facing API (R5, §7.6, §7.8, §6.2) ----
//
// Colocated applications reach istate and nothing else, exactly as a spoke
// and the Configuration UI do (R1, R2). Alarm and metric calls are relayed
// to their spoke through the same hub relay everything else uses, and config
// writes go through ConfigService, so /pst stays istate's alone (R4).

// Expands a dotted config path into nested YAML: "a.b.c" + "7" becomes
// "a:\n  b:\n    c: 7". ConfigService::set takes a YAML document, and an
// application sets one key at a time.
/// @brief Convert an application's dotted key into a nested YAML snippet.
/// @param key Dotted key ("a.b.c").
/// @param value Scalar value.
/// @return The nested YAML snippet.
static std::string dotted_key_to_yaml(const std::string& key, const std::string& value)
{
    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos <= key.size())
    {
        size_t dot = key.find('.', pos);
        if (dot == std::string::npos)
        {
            parts.push_back(key.substr(pos));
            break;
        }
        parts.push_back(key.substr(pos, dot - pos));
        pos = dot + 1;
    }
    std::string out;
    for (size_t i = 0; i + 1 < parts.size(); ++i) out += std::string(i * 2, ' ') + parts[i] + ":\n";
    out += std::string((parts.size() - 1) * 2, ' ') + parts.back() + ": " + value + "\n";
    return out;
}

class ApplicationApiImpl final : public istate::ApplicationApi::Service
{
  public:
    /// @brief Construct the application API service over the core (R5, §7.6, §7.8).
    /// @param core istate core.
    explicit ApplicationApiImpl(IstateCore& core) : core_(core)
    {
    }

    grpc::Status GetSystemInfo(grpc::ServerContext*, const istate::SystemInfoRequest*, istate::SystemInfo* reply) override
    {
        auto j = json_parse(core_.system_info_json());
        if (!j.ok()) return grpc::Status(grpc::StatusCode::INTERNAL, j.error.message);
        reply->set_hostname((*j).get_string("hostname"));
        reply->set_serial((*j).get_string("serial"));
        reply->set_hw_revision((*j).get_string("hw_revision"));
        reply->set_board_variant((*j).get_string("board_variant"));
        reply->set_firmware_version((*j).get_string("firmware_version"));
        reply->set_suite_version((*j).get_string("suite_version"));
        reply->set_config_schema_version((*j).get_string("config_schema_version"));
        reply->set_istate_state((*j).get_string("istate_state"));
        reply->set_provisioning_state((*j).get_string("provisioning_state"));
        reply->set_boot_id((*j).get_string("boot_id"));
        reply->set_boot_count(uint32_t((*j).get_int("boot_count")));
        reply->set_clean_shutdown((*j).get_bool("clean_shutdown"));
        return grpc::Status::OK;
    }

    grpc::Status GetConfig(grpc::ServerContext*, const istate::GetConfigRequest* req, istate::ConfigSnapshot* reply) override
    {
        auto doc = core_.config_service().get(req->daemon());
        if (!doc.ok()) return grpc::Status(grpc::StatusCode::NOT_FOUND, doc.error.str());
        reply->set_daemon(req->daemon());
        reply->set_yaml((*doc).to_yaml());
        for (const auto& kv : (*doc).origins()) (*reply->mutable_origins())[kv.first] = origin_name(kv.second);
        reply->set_schema_version(core_.pst().schema_version());
        return grpc::Status::OK;
    }

    /// @brief Application API: write config with origin=App (§6.2, attributed).
    /// @param req Set request (app name, dotted keys).
    /// @param reply Receives rejected paths and the error text.
    /// @return gRPC status.
    grpc::Status SetAppConfig(grpc::ServerContext*, const istate::SetAppConfigRequest* req, istate::SetConfigReply* reply) override
    {
        if (req->app().empty()) return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "app is required");
        if (req->key().empty()) return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "key is required");
        // Origin is forced to App and force is false: an application may add its
        // own keys but must never overwrite an operator's local edit (§4, §9).
        auto r = core_.config_service().set(req->daemon(), dotted_key_to_yaml(req->key(), req->value()), instr::Origin::App, /*force=*/false);
        reply->set_ok(r.ok);
        if (!r.ok) reply->set_error(r.error);
        for (const auto& p : r.rejected) reply->add_rejected_paths(p);
        if (r.ok)
        {
            const std::string detail = "{\"daemon\":\"" + req->daemon() + "\",\"key\":\"" + req->key() + "\"}";
            core_.audit().append(req->app(), "application", "config_set", detail, core_.clock());
            core_.audit().persist();
            core_.timeline().append("config_change", req->app(), detail, core_.clock());
        }
        return grpc::Status::OK;
    }

    /// @brief Application API: raise an alarm owned by the application (R5).
    /// @param req Raise request (owner, id, text).
    /// @param reply Receives the outcome.
    /// @return gRPC status.
    grpc::Status RaiseAlarm(grpc::ServerContext*, const istate::RaiseAlarmRequest* req, istate::AlarmAck* reply) override
    {
        if (req->owner().empty()) return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "owner is required: an alarm is declared by an application (R5)");
        JValue args = JValue::object();
        args.set("id", JValue(double(req->alarm_id())));
        args.set("owner", JValue(req->owner()));
        args.set("text", JValue(req->additional_text()));
        std::string corr;
        for (int i = 0; i < req->correlated_size(); ++i)
        {
            if (!corr.empty()) corr += ",";
            corr += std::to_string(req->correlated(i));
        }
        if (!corr.empty()) args.set("correlated", JValue(corr));
        return relay_alarm("raise", args, req->owner(), req->alarm_id(), reply);
    }

    /// @brief Application API: clear an alarm it owns.
    /// @param req Clear request (owner, id).
    /// @param reply Receives the outcome.
    /// @return gRPC status.
    grpc::Status ClearAlarm(grpc::ServerContext*, const istate::ClearAlarmRequest* req, istate::AlarmAck* reply) override
    {
        if (req->owner().empty()) return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "owner is required (R5)");
        JValue args = JValue::object();
        args.set("id", JValue(double(req->alarm_id())));
        args.set("owner", JValue(req->owner()));
        return relay_alarm("clear", args, req->owner(), req->alarm_id(), reply);
    }

    /// @brief Application API: register a metric with Telemetry (§7.8).
    /// @param req Registration request (name, unit, type, app).
    /// @param reply Receives the outcome ack.
    /// @return gRPC status.
    grpc::Status RegisterMetric(grpc::ServerContext*, const istate::RegisterMetricRequest* req, common::Ack* reply) override
    {
        if (req->app().empty() || req->name().empty()) return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "app and name are required");
        JValue args = JValue::object();
        args.set("name", JValue(req->name()));
        args.set("unit", JValue(req->unit()));
        args.set("type", JValue(req->type()));
        args.set("app", JValue(req->app()));
        auto r = relay("telemetry", "register-metric", args);
        if (!r.first) return grpc::Status(grpc::StatusCode::UNAVAILABLE, r.second);
        reply->set_ok(true);
        return grpc::Status::OK;
    }

    /// @brief Application API: report metric samples.
    /// @param req Samples batched by the application.
    /// @param reply Receives per-sample outcomes.
    /// @return gRPC status.
    grpc::Status ReportMetrics(grpc::ServerContext*, const istate::ReportMetricsRequest* req, istate::ReportMetricsReply* reply) override
    {
        uint32_t accepted = 0, rejected = 0;
        std::string last_error;
        for (const auto& s : req->samples())
        {
            if (s.name().empty())
            {
                ++rejected;
                last_error = "sample with empty metric name";
                continue;
            }
            JValue args = JValue::object();
            args.set("metric", JValue(s.name()));
            args.set("value", JValue(s.value()));
            auto r = relay("telemetry", "ingest", args);
            if (r.first) { ++accepted; }
            else
            {
                ++rejected;
                last_error = r.second;
            }
        }
        reply->set_accepted(accepted);
        reply->set_rejected(rejected);
        if (rejected) reply->set_error(last_error);
        return grpc::Status::OK;
    }

  private:
    // Relays one command to a spoke and reports whether it succeeded. Returns
    // {ok, message}; a spoke that is down is Unavailable, never a hang (R10).
    /// @brief Relay a command to a spoke and wait for its ack.
    /// @param daemon Spoke to relay to.
    /// @param op Operation name.
    /// @param args Parsed argument object.
    /// @param data_json JSON payload relayed with the command.
    /// @return (delivered, ack JSON or error).
    std::pair<bool, std::string> relay(const std::string& daemon, const std::string& op, const JValue& args, std::string* data_json = nullptr)
    {
        common::Command cmd;
        cmd.set_op(op);
        cmd.set_json_args(args.dump());
        cmd.set_issued_by("application");
        auto fut = core_.relay_command(daemon, cmd);
        if (fut.wait_for(std::chrono::seconds(5)) != std::future_status::ready) return {false, daemon + " not responsive"};
        auto j = json_parse(fut.get());
        if (!j.ok()) return {false, j.error.message};
        bool ok = false;
        if (const JValue* v = (*j).find("ok")) ok = v->as_bool();
        if (ok)
        {
            if (data_json)
                if (const JValue* d = (*j).find("data")) *data_json = d->dump();
            return {true, ""};
        }
        std::string msg = daemon + " rejected " + op;
        if (const JValue* e = (*j).find("error"))
            if (const JValue* m = e->find("message")) msg = m->as_string();
        return {false, msg};
    }

    /// @brief Relay an alarm raise/clear through the Alarms daemon on behalf of an application.
    /// @param op Operation name (raise/clear).
    /// @param args Parsed argument object.
    /// @param owner Alarm owner.
    /// @param alarm_id Packed alarm id.
    /// @param reply Receives the alarm-operation outcome.
    /// @return gRPC status reflecting the outcome.
    grpc::Status relay_alarm(const std::string& op, const JValue& args, const std::string& owner, uint32_t alarm_id, istate::AlarmAck* reply)
    {
        std::string data;
        auto r = relay("alarms", op, args, &data);
        reply->set_accepted(r.first);
        if (!r.first)
        {
            reply->set_error(r.second);
            // A declared alarm that cannot reach the alarms daemon is not silently
            // lost: it is a reportable condition, and the caller is told.
            return grpc::Status(grpc::StatusCode::UNAVAILABLE, r.second);
        }
        auto j = json_parse(data);
        if (j.ok())
        {
            if (const JValue* a = (*j).find("action")) reply->set_action(a->as_string());
            if (const JValue* n = (*j).find("needs_snapshot")) reply->set_needs_snapshot(n->as_bool());
        }
        core_.timeline().append("alarm", owner, "{\"id\":" + std::to_string(alarm_id) + ",\"op\":\"" + op + "\"}", core_.clock());
        return grpc::Status::OK;
    }

    IstateCore& core_;
};

// ---- server builder ----

/// @brief Build and start the gRPC server hosting every hub service.
/// @param core istate core the hubs ingest into.
/// @param run_dir Directory holding the sockets.
/// @param services Receives the built hub services.
/// @return The started server, or nullptr when startup failed.
std::unique_ptr<grpc::Server> build_hub_server(IstateCore& core, const std::string& run_dir, std::vector<std::unique_ptr<grpc::Service>>* services)
{
    grpc::ServerBuilder builder;
    // Ownership can only be applied once the socket file exists, which is
    // after BuildAndStart — applying it here (as this once did) chmod'd a
    // path that was not there yet and silently achieved nothing.
    std::vector<std::string> socket_names;
    auto own = [&](const std::string& name) {
        std::string path = run_dir + "/" + name + ".sock";
        builder.AddListeningPort(instr::transport::uds_target(path), grpc::InsecureServerCredentials());
        socket_names.push_back(name);
        return path;
    };
    auto monitor = std::make_unique<MonitorHubImpl>(core, "monitord");
    auto network = std::make_unique<NetworkHubImpl>(core, "networkd");
    auto hardware = std::make_unique<HardwareHubImpl>(core, "hardware");
    auto faults = std::make_unique<FaultHubImpl>(core, "faults");
    auto alarms = std::make_unique<AlarmHubImpl>(core, "alarms");
    auto logs = std::make_unique<LogHubImpl>(core, "logmanager");
    auto telemetry = std::make_unique<TelemetryHubImpl>(core, "telemetry");
    auto ota = std::make_unique<OtaHubImpl>(core, "ota");
    auto backup = std::make_unique<BackupHubImpl>(core, "backup");
    auto config = std::make_unique<ConfigurationApiImpl>(core);
    auto application = std::make_unique<ApplicationApiImpl>(core);

    // Hub-bound routing (R1: everything reaches a spoke through istate). This
    // is what carries config deliveries, liveness pings, and relayed data such
    // as monitord samples on their way to telemetry. Without it the core holds
    // a null relay and every one of those silently does nothing.
    std::map<std::string, std::function<bool(const GenericHubMsg&)>> routes;
    auto route = [&routes](const std::string& name, auto* impl) {
        routes[name] = [impl](const GenericHubMsg& m) {
            if (!impl->spoke_registered()) return false; // no session to push into
            impl->push(m);
            return true;
        };
    };
    route("monitord", monitor.get());
    route("networkd", network.get());
    route("hardware", hardware.get());
    route("faults", faults.get());
    route("alarms", alarms.get());
    route("logmanager", logs.get());
    route("telemetry", telemetry.get());
    route("ota", ota.get());
    route("backup", backup.get());
    core.set_relay_fn([routes](const std::string& daemon, const GenericHubMsg& m) {
        auto it = routes.find(daemon);
        return it != routes.end() && it->second(m);
    });

    own("monitord");
    builder.RegisterService(monitor.get());
    own("networkd");
    builder.RegisterService(network.get());
    own("hardware");
    builder.RegisterService(hardware.get());
    own("faults");
    builder.RegisterService(faults.get());
    own("alarms");
    builder.RegisterService(alarms.get());
    own("logmanager");
    builder.RegisterService(logs.get());
    own("telemetry");
    builder.RegisterService(telemetry.get());
    own("ota");
    builder.RegisterService(ota.get());
    own("backup");
    builder.RegisterService(backup.get());
    own("configuration");
    builder.RegisterService(config.get());
    own("application");
    builder.RegisterService(application.get());

    if (services)
    {
        services->push_back(std::move(monitor));
        services->push_back(std::move(network));
        services->push_back(std::move(hardware));
        services->push_back(std::move(faults));
        services->push_back(std::move(alarms));
        services->push_back(std::move(logs));
        services->push_back(std::move(telemetry));
        services->push_back(std::move(ota));
        services->push_back(std::move(backup));
        services->push_back(std::move(config));
        services->push_back(std::move(application));
    }
    auto server = builder.BuildAndStart();
    if (server)
    {
        size_t owned = 0;
        for (const auto& name : socket_names)
            if (own_socket(run_dir + "/" + name + ".sock", name, &core.log())) ++owned;
        if (owned != socket_names.size()) core.log().warning("istate", "socket ownership applied to " + std::to_string(owned) + " of " + std::to_string(socket_names.size()) + " sockets; per-daemon access control is degraded");
    }
    return server;
}

// ---- HQ session client ----

/// @brief Resolve the gRPC target istate should use for the HQ session (§3.4).
///
/// Priority: a local bridge socket (run_dir/hq.sock), then the enrolled tunnel
/// configuration's gRPC peer address (system/networkd/wg-peer.yaml), then the
/// configured HQ endpoint (`hq_endpoint`). The bridge is a deliberate override
/// for a build host or a device whose tunnel is terminated elsewhere; on a
/// normal device the endpoint HQ returned at enrollment is what networkd
/// brings the tunnel up against, so dialling that is the only address that can
/// work.
std::string hq_target_from_tunnel(IstateCore& core)
{
    const std::string bridge = core.options().run_dir + "/hq.sock";
    if (::access(bridge.c_str(), F_OK) == 0) return transport::uds_target(bridge);
    // Enrolled tunnel configuration (written by provisioning, §6.2).
    auto tun = core.pst().read_protected("system/networkd/wg-peer.yaml");
    if (tun.ok())
    {
        auto j = json_parse(*tun);
        if (j.ok())
        {
            // The tunnel's HQ address is what the HqPeer session connects to
            // (a gRPC listener inside the tunnel, §3.4); fall back to the
            // public endpoint when no separate address was returned.
            std::string addr = (*j).get_string("hq_addr");
            if (addr.empty()) addr = (*j).get_string("hq_endpoint");
            if (!addr.empty()) return addr;
        }
    }
    // Configured endpoint (origin-tracked in istate's own config).
    const std::string ep = core.options().hq_endpoint;
    if (!ep.empty()) return ep;
    return std::string();
}

/// @brief Construct the HQ client over the tunnel target.
/// @param core istate core.
/// @param log Logger.
/// @param hq_target HQ tunnel target.
HqClient::HqClient(IstateCore& core, Logger& log, const std::string& hq_target) : core_(core), log_(log), target_(hq_target)
{
}

/// @brief Start the session loop.
void HqClient::start()
{
    running_ = true;
    // The session owns the northbound send hook: this is the only production
    // path that can put a record on the wire, so without it drain_northbound()
    // refuses every record and enrollment never leaves the device (R2, §3.4).
    // The hook is set before the thread starts and cleared on stop so a
    // destroyed HqClient can never be called by a late drain.
    core_.set_hq_send([this](const std::string& type, const std::string& json) { return send_frame(type, json); });
    thread_ = std::thread([this] { run_loop(); });
}

/// @brief Stop the session loop.
void HqClient::stop()
{
    running_ = false;
    // Cancel the in-flight Session: the reader is parked in rw->Read(), which
    // returns only when HQ speaks or the RPC is cancelled. Without this the
    // join below hangs on a quiet session.
    {
        std::lock_guard<std::mutex> lk(ctx_mu_);
        if (active_ctx_) active_ctx_->TryCancel();
    }
    core_.set_hq_send(nullptr);
    if (thread_.joinable()) thread_.join();
}

/// @brief Push one northbound record onto the live HQ session.
///
/// The stream is written under the session write lock so the heartbeat,
/// control replies and spooled records never interleave a gRPC Write.
/// @param type Spool class name (telemetry/fault/alarm/log_ref/event).
/// @param json Record JSON payload.
/// @return True when the record was written to the stream.
bool HqClient::send_frame(const std::string& type, const std::string& json)
{
    if (!connected_.load()) return false;
    std::lock_guard<std::mutex> lk(write_mu_);
    if (!connected_.load() || !active_rw_) return false;
    istate::DeviceFrame f;
    // The payload shape follows the spool class: events and faults have typed
    // frames, the rest ride as canary JSON so the wire format stays v1.
    if (type == "event")
    {
        auto* ev = f.mutable_events();
        auto* te = ev->add_events();
        auto j = json_parse(json);
        te->set_seq(j.ok() ? uint64_t((*j).get_number("seq", 0)) : 0);
        te->set_kind(j.ok() ? (*j).get_string("kind") : std::string());
        te->set_actor(j.ok() ? (*j).get_string("actor") : std::string());
        te->set_detail_json(json);
    }
    else if (type == "fault")
    {
        auto* ff = f.mutable_faults();
        auto* fe = ff->add_faults();
        auto j = json_parse(json);
        if (j.ok())
        {
            fe->set_fault_id(uint32_t((*j).get_number("fault_id", 0)));
            fe->set_rule((*j).get_string("rule"));
            fe->set_raw_line((*j).get_string("raw_line"));
            fe->set_occurrences(uint32_t((*j).get_number("occurrences", 1)));
        }
    }
    else { f.set_canary_json(json); }
    if (!active_rw_->Write(f)) return false;
    ++frames_sent_;
    return true;
}

/// @brief Session loop with jittered backoff between attempts.
void HqClient::run_loop()
{
    // The HQ session is last in the startup order and never a precondition
    // for local operation (§7.1). Jittered exponential backoff on reconnect
    // (§3.4/§11); fleet-wide simultaneous boot does not stampede HQ.
    while (running_.load())
    {
        if (try_session()) { backoff_.reset(); }
        else
        {
            double d = backoff_.next();
            log_.info("istate", "HQ session retry in " + std::to_string(d) + "s");
            double slept = 0;
            while (slept < d && running_.load())
            {
                struct timespec ts
                {
                    0, 100 * 1000 * 1000
                };
                nanosleep(&ts, nullptr);
                slept += 0.1;
            }
        }
    }
}

/// @brief One HQ session: stream spooled data, receive pushes and commands.
bool HqClient::try_session()
{
    auto channel = grpc::CreateCustomChannel(target_, grpc::InsecureChannelCredentials(), grpc::ChannelArguments());
    auto stub = istate::HqPeer::NewStub(channel);
    grpc::ClientContext ctx;
    {
        std::lock_guard<std::mutex> lk(ctx_mu_);
        if (!running_.load()) return false;
        active_ctx_ = &ctx;
    }
    struct CtxGuard
    {
        HqClient* self;
        ~CtxGuard()
        {
            std::lock_guard<std::mutex> lk(self->ctx_mu_);
            self->active_ctx_ = nullptr;
        }
    } ctx_guard{this};
    auto rw = stub->Session(&ctx);
    // Publish the writer before connected_ flips: send_frame() acquires
    // write_mu_ and checks active_rw_ under it.
    {
        std::lock_guard<std::mutex> lk(write_mu_);
        active_rw_ = rw.get();
    }
    connected_ = true;
    core_.hq_session().on_connected();
    log_.info("istate", "HQ session established");

    // Reader thread: HQ frames (config push / OTA command / backpressure).
    std::atomic<bool> open{true};
    auto& write_mu = write_mu_;
    // Reader thread: drains HQ replies so the writer never blocks on a full stream buffer.
    std::thread reader([this, &rw, &open, &write_mu] {
        istate::HqFrame hf;
        while (open.load() && rw->Read(&hf))
        {
            if (hf.has_heartbeat())
            {
                istate::DeviceFrame ack;
                ack.mutable_heartbeat_ack()->set_sequence(hf.heartbeat().sequence());
                ack.mutable_heartbeat_ack()->set_mono_ns(core_.clock().mono_ns());
                std::lock_guard<std::mutex> lk(write_mu);
                if (!rw->Write(ack)) open = false;
            }
            else if (hf.has_control())
            {
                const auto& request = hf.control();
                common::Command command;
                command.set_id(request.request_id());
                command.set_op(request.op());
                command.set_json_args(request.json_args());
                command.set_issued_by("hq");
                istate::DeviceFrame result;
                auto* reply = result.mutable_control_reply();
                reply->set_request_id(request.request_id());
                reply->set_actor("hq");
                if (!control_allowed("hq", request.op()))
                {
                    reply->set_code("permission-denied");
                    reply->set_message("operation is not permitted for HQ");
                }
                else
                {
                    auto future = core_.relay_command(request.daemon(), command);
                    if (future.wait_for(std::chrono::milliseconds(request.deadline_ms() == 0 ? 5000 : request.deadline_ms())) != std::future_status::ready)
                    {
                        reply->set_code("deadline-exceeded");
                        reply->set_message("daemon " + request.daemon() + " did not respond");
                    }
                    else
                    {
                        auto parsed = json_parse(future.get());
                        if (parsed.ok())
                        {
                            reply->set_ok((*parsed).get_bool("ok"));
                            if (const auto* data = (*parsed).find("data")) reply->set_json_payload(data->dump());
                            if (const auto* error = (*parsed).find("error"))
                            {
                                reply->set_code(error->get_string("code"));
                                reply->set_message(error->get_string("message"));
                            }
                        }
                        else
                        {
                            reply->set_code("invalid-response");
                            reply->set_message(parsed.error.message);
                        }
                    }
                }
                std::lock_guard<std::mutex> lk(write_mu);
                if (!rw->Write(result)) open = false;
            }
            else if (hf.has_backpressure()) { core_.set_hq_backpressure(hf.backpressure().pause()); }
            else if (hf.has_config_push())
            {
                // Signed config push verified on device (§9).
                auto r = core_.config_service().apply_signed(hf.config_push().daemon(), hf.config_push().yaml(), hf.config_push().key_id(), hf.config_push().signature(), crypto::hex_encode(hf.config_push().hmac()), core_.enrollment_secret());
                if (r.ok())
                {
                    log_.info("istate", "signed config push applied for " + hf.config_push().daemon());
                    if (core_.config_service().last_push_used_legacy_hmac())
                        log_.warning("istate", "config push verified by shared secret, not signature: provision an "
                                               "HQ signing key on this device");
                    // The spoke runs on what /pst now holds (R4).
                    core_.deliver_config(hf.config_push().daemon());
                }
                else
                {
                    log_.error("istate", "signed config push REFUSED: " + r.error.message);
                    core_.push_event_to_spool("{\"kind\":\"config_push_refused\",\"daemon\":\"" + hf.config_push().daemon() + "\"}");
                }
            }
            else if (hf.has_ota_command() || hf.has_command())
            {
                const common::Command& cmd = hf.has_ota_command() ? hf.ota_command() : hf.command();
                // Target resolution (task 009, H13): ota_command is always
                // OTA; a generic command must name its daemon in json_args.
                // Command.issued_by is the audit issuer, not a routing key —
                // the old code relayed generic commands to a non-existent
                // "hq" daemon.
                std::string daemon = hf.has_ota_command() ? std::string("ota") : std::string();
                if (daemon.empty())
                {
                    auto j = json_parse(cmd.json_args());
                    if (j.ok() && !(*j).get_string("daemon").empty()) daemon = (*j).get_string("daemon");
                }
                if (daemon.empty())
                {
                    log_.error("istate", "HQ generic command refused: no daemon in json_args");
                    core_.push_event_to_spool("{\"kind\":\"hq_command_refused\",\"reason\":\"no_daemon\"}");
                }
                else if (!control_allowed("hq", cmd.op()))
                {
                    // HQ may not run destructive spoke operations (authorization
                    // matrix): deny here, not only on the Control() path.
                    log_.error("istate", "HQ generic command refused: op '" + cmd.op() + "' is not permitted for HQ");
                    core_.push_event_to_spool("{\"kind\":\"hq_command_refused\",\"reason\":\"permission-denied\",\"op\":\"" + cmd.op() + "\"}");
                }
                else { core_.relay_command(daemon, cmd); }
            }
        }
        open = false;
    });

    // Writer: drain the northbound spool while connected (with pacing so a
    // fleet booting together honours backpressure, §11).
    auto next_heartbeat = std::chrono::steady_clock::now();
    uint64_t heartbeat_sequence = 0;
    while (open.load() && running_.load())
    {
        if (std::chrono::steady_clock::now() >= next_heartbeat)
        {
            istate::DeviceFrame heartbeat;
            auto* hb = heartbeat.mutable_heartbeat();
            hb->set_peer("istate");
            hb->set_sequence(++heartbeat_sequence);
            hb->set_mono_ns(core_.clock().mono_ns());
            hb->set_ready(true);
            hb->set_health(common::HEALTH_PASS);
            {
                std::lock_guard<std::mutex> lk(write_mu);
                if (!rw->Write(heartbeat))
                {
                    open = false;
                    break;
                }
            }
            next_heartbeat = std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(core_.options().heartbeat_interval_s));
        }
        if (core_.hq_backpressured())
        {
            struct timespec ts
            {
                0, 200 * 1000 * 1000
            };
            nanosleep(&ts, nullptr);
            continue;
        }
        auto rep = core_.drain_northbound(50);
        if (rep.sent == 0 && !rep.paused)
        {
            struct timespec ts
            {
                0, 500 * 1000 * 1000
            };
            nanosleep(&ts, nullptr);
        }
        if (core_.hq_session().state() == istate::HqSession::State::Backpressured) continue;
    }
    open = false;
    reader.join();
    connected_ = false;
    {
        std::lock_guard<std::mutex> lk(write_mu_);
        active_rw_ = nullptr;
    }
    core_.hq_session().on_disconnected();
    return true;
}

} // namespace istate
} // namespace instr