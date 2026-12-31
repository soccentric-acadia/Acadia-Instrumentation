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
 * @file daemons/istate/include/instr/istate/hubs.h
 * @brief gRPC server wiring: nine per-spoke hub services (one socket per
 *
 * daemon, mode 0660 owned instr:<daemon>), the Configuration API (§3.3),
 * and the HQ session client (istate dials HqPeer over the tunnel, §3.4).
 *
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <grpcpp/grpcpp.h>

#include "alarms.grpc.pb.h"
#include "backup.grpc.pb.h"
#include "faults.grpc.pb.h"
#include "hardware.grpc.pb.h"
#include "istate.grpc.pb.h"
#include "logmanager.grpc.pb.h"
#include "monitord.grpc.pb.h"
#include "networkd.grpc.pb.h"
#include "ota.grpc.pb.h"
#include "telemetry.grpc.pb.h"

#include "instr/istate/core.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

/// @brief Remote-actor authorization gate for `Control`/HQ commands (§3.2, §10).
///
/// Only the three sanctioned actors may operate; `hq` is denied the
/// destructive operations regardless of hyphen/underscore spelling (task 009,
/// H4: the deny list is table-name-based, not string-luck).
/// @param actor Requested actor (configuration / hq / local).
/// @param op Operation name from the command tables.
/// @return True when the actor may run @p op.
bool control_allowed(const std::string& actor, const std::string& op);

/// @brief Builds and runs the full gRPC server for istate (all hub services).
///
/// Hub impls derive from the generated nested `<X>Hub::Service` classes.
/// Socket paths are /run/instrumentation/<daemon>.sock (created by istate, §3.1)
/// plus configuration.sock.
///
/// @param core istate core the hubs ingest into.
/// @param run_dir Directory holding the sockets.
/// @param services Receives the built hub services (for the server's lifetime).
/// @return The started server, or nullptr when startup failed.
std::unique_ptr<grpc::Server> build_hub_server(IstateCore& core, const std::string& run_dir, std::vector<std::unique_ptr<grpc::Service>>* services);

/// @brief Resolve the gRPC target istate should use for the HQ session (§3.4).
///
/// Priority: a local bridge socket (run_dir/hq.sock, for a device whose
/// tunnel is terminated elsewhere or a build host), then the enrolled tunnel
/// configuration's gRPC peer address (system/networkd/wg-peer.yaml), then the
/// configured HQ endpoint (`hq_endpoint` from istate's own config). Returns an
/// empty string when no target can be derived, in which case the session stays
/// disabled and the northbound spool retains (R10).
/// @param core istate core.
/// @return "unix:<path>" or a host:port gRPC target; empty when unprovisioned.
std::string hq_target_from_tunnel(IstateCore& core);

/// @brief HQ session client: dials HqPeer over the tunnel, pushes spooled data,
/// receives config pushes / OTA commands / backpressure.
class HqClient
{
  public:
    /// @brief Construct the client over @p hq_target.
    /// @param core istate core.
    /// @param log Logger.
    /// @param hq_target HQ tunnel target.
    HqClient(IstateCore& core, Logger& log, const std::string& hq_target);
    /// @brief Start the session loop.
    void start();
    /// @brief Stop the session loop.
    void stop();
    /// @brief True while a session is established.
    bool connected() const
    {
        return connected_;
    }

  private:
    /// @brief Reconnect loop with jittered backoff.
    void run_loop();
    /// @brief One session attempt.
    /// @return True when the condition holds; false otherwise.
    bool try_session();
    /// @brief Push one northbound record onto the live session stream.
    /// @param type Spool class (telemetry/fault/alarm/log_ref/event).
    /// @param json Record payload.
    /// @return True when a live session accepted the frame.
    bool send_frame(const std::string& type, const std::string& json);

    IstateCore& core_;               ///< istate core (not owned).
    Logger& log_;                     ///< Logger (not owned).
    std::string target_;              ///< HQ tunnel target.
    std::thread thread_;              ///< Thread running run_loop().
    std::atomic<bool> running_{false};      ///< Lifecycle flag.
    std::atomic<bool> connected_{false};    ///< Session state.
    JitteredBackoff backoff_{2.0, 60.0};   ///< Reconnect backoff.
    std::mutex write_mu_;             ///< Serialises stream writes (heartbeat, replies, spooled records).
    std::mutex ctx_mu_;               ///< Guards active_ctx_.
    grpc::ClientContext* active_ctx_ = nullptr;   ///< In-flight Session context (cancel on stop).
    grpc::ClientReaderWriter<istate::DeviceFrame, istate::HqFrame>* active_rw_ = nullptr;   ///< Live stream reader/writer (guarded by write_mu_).
    std::atomic<uint64_t> frames_sent_{0};   ///< Records written to the live session.
};

} // namespace istate
} // namespace instr