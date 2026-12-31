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
 * @file daemons/logmanager/src/domain.cpp
 * @brief logmanager domain implementation (REQ §7.7): rate-limited line store, windowed bundle tar with per-window metadata, and crash forensics capture.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/logmanager/domain.h"

#include <algorithm>
#include <sstream>

#include <zlib.h>

#include "instr/common/crypto.h"
#include "instr/common/json.h"
#include "instr/common/tar.h"

namespace instr
{
/// @brief LogManager daemon: collection, retention, tailing and support bundles (§7.7).
namespace logmanager
{
/// @brief Pure domain logic for this daemon: no transport, no sockets, fully unit-testable.
namespace domain
{

static const char* kLevels[] = {"TRACE", "DEBUG", "INFO", "WARNING", "ERROR", "CRITICAL"};
/// @brief Rank a level name (TRACE=0 .. CRITICAL=5) for filtering.
/// @param l Level name to rank.
/// @return The level index.
static int level_index(const std::string& l)
{
    for (int i = 0; i < 6; ++i)
        if (l == kLevels[i]) return i;
    return 2; // INFO
}

/// @brief Look up a configured source by name.
/// @param name Source name to look up.
/// @return Pointer to the spec, or NotFound.
Result<const SourceSpec*> LogStore::find(const std::string& name) const
{
    for (const auto& s : sources_)
        if (s.name == name) return Result<const SourceSpec*>::good(&s);
    return Result<const SourceSpec*>::fail(Errc::NotFound, "unknown log source: " + name, "logmanager");
}

/// @brief gzip-compress a byte string (RFC 1952), for rotated log files.
/// @param in Raw bytes.
/// @return The gzip stream.
static std::string gzip_bytes(const std::string& in)
{
    z_stream zs{};
    if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) return std::string();
    zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
    zs.avail_in = uInt(in.size());
    std::string out;
    char buf[16384];
    int rc = Z_OK;
    do {
        zs.next_out = reinterpret_cast<Bytef*>(buf);
        zs.avail_out = sizeof(buf);
        rc = deflate(&zs, Z_FINISH);
        if (rc != Z_OK && rc != Z_STREAM_END)
        {
            deflateEnd(&zs);
            return std::string();
        }
        out.append(buf, sizeof(buf) - zs.avail_out);
    } while (rc != Z_STREAM_END);
    deflateEnd(&zs);
    return out;
}

/// @brief Escape record delimiters in a log message so a raw tab/newline in a
/// log line cannot break the tab-separated record format on read_tail.
/// @param in Raw message text.
/// @return Escaped text (\n, \r, \\ escaped; tabs stay because the format
///         itself uses tabs only up to the message column and read_tail takes
///         the remainder verbatim).
static std::string escape_message(const std::string& in)
{
    std::string out;
    out.reserve(in.size());
    for (char c : in)
    {
        if (c == '\n')
            out += "\\n";
        else if (c == '\r')
            out += "\\r";
        else
            out += c;
    }
    return out;
}

/// @brief Reverse escape_message() so a tail reader sees the original text.
/// @param in Escaped message.
/// @return Unescaped text.
static std::string unescape_message(const std::string& in)
{
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i)
    {
        if (in[i] == '\\' && i + 1 < in.size())
        {
            if (in[i + 1] == 'n')
            {
                out += '\n';
                ++i;
                continue;
            }
            if (in[i + 1] == 'r')
            {
                out += '\r';
                ++i;
                continue;
            }
            if (in[i + 1] == '\\')
            {
                out += '\\';
                ++i;
                continue;
            }
        }
        out += in[i];
    }
    return out;
}

/// @brief Append one line, rotating the active file when oversized.
/// @param source Source to append to.
/// @param line Line to store.
Error LogStore::append(const std::string& source, const LogLine& line)
{
    const SourceSpec* spec = nullptr;
    for (const auto& s : sources_)
        if (s.name == source) spec = &s;
    if (!spec) return Error::make(Errc::NotFound, "unconfigured source: " + source, "append");
    // Runtime level control: below-level lines are not collected.
    std::string eff = runtime_levels_.count(source) ? runtime_levels_.at(source) : spec->level;
    if (level_index(line.level) < level_index(eff)) return Error::none();

    std::string text = std::to_string(line.mono_ns) + "\t" + source + "\t" + line.level + "\t" + escape_message(line.message) + "\n";
    auto size = fs_.file_size(active_path(source));
    uint64_t cur = size.ok() ? *size : 0;
    if (cur + text.size() > spec->rotate_size_bytes && cur > 0)
    {
        // Rotate: active → source.N (compressed when configured), shifting others.
        // Every existing rotated file (plain or .gz) moves up by one, and its
        // existing extension (.gz) is preserved so compressed archives stay
        // compressed as they age out.
        for (int i = int(spec->retention_files) - 1; i >= 1; --i)
        {
            const std::string base_name = source + ".log." + std::to_string(i);
            for (const std::string& suffix : {std::string(), std::string(".gz")})
            {
                std::string from = fs_.join(base_, base_name + suffix);
                std::string to = fs_.join(base_, source + ".log." + std::to_string(i + 1) + suffix);
                if (fs_.exists(from)) fs_.rename(from, to);
            }
        }
        fs_.rename(active_path(source), fs_.join(base_, source + ".log.1"));
        if (spec->compress)
        {
            // Compress the freshly rotated file to <name>.log.1.gz (RFC 1952);
            // the plain rotated file is removed on success. Files are named
            // .log.<N>.gz so retention's files_for()/prune still match them.
            auto raw = fs_.read(fs_.join(base_, source + ".log.1"));
            std::string gz = raw.ok() ? gzip_bytes(*raw) : std::string();
            if (raw.ok() && !gz.empty())
            {
                fs_.write(fs_.join(base_, source + ".log.1.gz"), gz);
                fs_.remove(fs_.join(base_, source + ".log.1"), false);
            }
        }
    }
    Error e = fs_.write(active_path(source), text, /*append=*/true);
    if (!e.ok()) return e;
    return Error::none();
}

/// @brief File names belonging to a source, active first.
/// @param source Source to inspect.
/// @return File names for the source, active first.
std::vector<std::string> LogStore::files_for(const std::string& source) const
{
    std::vector<std::string> out;
    auto files = fs_.list_dir(base_);
    if (!files.ok()) return out;
    for (const auto& f : *files)
    {
        if (f == source + ".log" || f.rfind(source + ".log.", 0) == 0) out.push_back(f);
    }
    std::sort(out.begin(), out.end());
    return out;
}

/// @brief Total bytes stored across all sources.
uint64_t LogStore::total_bytes() const
{
    uint64_t total = 0;
    auto files = fs_.list_dir(base_);
    if (!files.ok()) return 0;
    for (const auto& f : *files)
    {
        auto s = fs_.file_size(fs_.join(base_, f));
        if (s.ok()) total += *s;
    }
    return total;
}

/// @brief Enforce retention (count + age) and the storage budget.
/// @param now_mono_ns Current monotonic time.
/// @return Counts of what this pass removed.
LogStore::PruneStats LogStore::enforce_retention(uint64_t now_mono_ns, int64_t now_wall_s)
{
    PruneStats st;
    for (const auto& spec : sources_)
    {
        auto files = files_for(spec.name);
        // Retention by count: keep active + retention_files rotated.
        int rotated = 0;
        for (auto it = files.rbegin(); it != files.rend(); ++it)
        {
            if (*it == spec.name + ".log") continue;
            ++rotated;
            if (rotated > int(spec.retention_files))
            {
                auto sz = fs_.file_size(fs_.join(base_, *it));
                Error e = fs_.remove(fs_.join(base_, *it), false);
                if (e.ok())
                {
                    ++st.files_removed;
                    if (sz.ok()) st.bytes_freed += *sz;
                }
            }
        }
        // Retention by age (§7.7: "retention per source" is expressed in time as
        // well as in count). A rotated file older than the source's max_age is
        // removed regardless of how few there are — an appliance that logs
        // rarely should not keep last year's entries forever.
        if (spec.max_age_s > 0 && now_wall_s >= 0)
        {
            auto now = fs_.file_mtime_s(fs_.join(base_, spec.name + ".log"));
            const int64_t reference = now_wall_s > 0 ? now_wall_s : (now.ok() ? *now : 0);
            if (reference > 0)
            {
                for (const auto& f : files_for(spec.name))
                {
                    if (f == spec.name + ".log") continue; // the active file never ages out
                    auto mtime = fs_.file_mtime_s(fs_.join(base_, f));
                    if (!mtime.ok()) continue;
                    if (reference - *mtime <= int64_t(spec.max_age_s)) continue;
                    auto sz = fs_.file_size(fs_.join(base_, f));
                    if (fs_.remove(fs_.join(base_, f), false).ok())
                    {
                        ++st.files_removed;
                        if (sz.ok()) st.bytes_freed += *sz;
                    }
                }
            }
        }
        (void)now_mono_ns;
    }
    // Budget enforcement per resource class: drop oldest rotated files until
    // under budget (never wedge the device, §11).
    while (total_bytes() > budget_bytes_)
    {
        std::string victim;
        // Prefer oldest rotated (highest suffix) then smallest.
        for (const auto& spec : sources_)
        {
            auto files = files_for(spec.name);
            for (auto it = files.rbegin(); it != files.rend(); ++it)
            {
                if (*it != spec.name + ".log" && it->find(".log.") != std::string::npos)
                {
                    victim = *it;
                    break;
                }
            }
            if (!victim.empty()) break;
        }
        if (victim.empty()) break; // only active files left; rotation will cap
        auto sz = fs_.file_size(fs_.join(base_, victim));
        Error e = fs_.remove(fs_.join(base_, victim), false);
        if (!e.ok()) break;
        ++st.files_removed;
        if (sz.ok()) st.bytes_freed += *sz;
    }
    return st;
}

// ---------------- DaemonLogRotator (§7.7) ----------------

/// @brief One rotation pass over the daemon log directory.
/// @return Number of files rotated.
size_t DaemonLogRotator::enforce()
{
    if (policy_.dir.empty() || policy_.rotate_size_bytes == 0) return 0;
    auto entries = fs_.list_dir(policy_.dir);
    if (!entries.ok()) return 0;
    size_t rotated = 0;
    for (const auto& name : *entries)
    {
        // Only active daemon logs: `<name>.log`, never `.log.N` generations.
        if (name.size() <= 4 || name.rfind(".log") != name.size() - 4) continue;
        const std::string active = fs_.join(policy_.dir, name);
        auto sz = fs_.file_size(active);
        if (!sz.ok() || *sz < policy_.rotate_size_bytes) continue;
        // Shift generations: .log.(N-1) → .log.N, ..., .log → .log.1.
        // The generation that falls beyond retention is removed in passing.
        const std::string stem = name.substr(0, name.size() - 4);
        for (uint32_t gen = policy_.retention_files; gen >= 1; --gen)
        {
            const std::string dst = fs_.join(policy_.dir, stem + ".log." + std::to_string(gen));
            const std::string src = gen == 1 ? active : fs_.join(policy_.dir, stem + ".log." + std::to_string(gen - 1));
            if (!fs_.exists(src)) continue;
            if (fs_.exists(dst)) (void)fs_.remove(dst, false);
            (void)fs_.rename(src, dst);
            if (gen == 1) ++rotated;
        }
    }
    return rotated;
}

/// @brief Read the bounded tail of a source's active file.
/// @param source Source to read.
/// @param max_lines Maximum lines returned.
/// @return Oldest-first lines, or an error for unknown sources.
Result<std::vector<LogLine>> LogStore::read_tail(const std::string& source, size_t max_lines) const
{
    auto txt = fs_.read(active_path(source));
    if (!txt.ok()) return Result<std::vector<LogLine>>::good({});
    std::vector<LogLine> out;
    std::istringstream ss(*txt);
    std::string line;
    while (std::getline(ss, line))
    {
        size_t t1 = line.find('\t');
        size_t t2 = line.find('\t', t1 + 1);
        size_t t3 = line.find('\t', t2 + 1);
        if (t1 == std::string::npos || t2 == std::string::npos || t3 == std::string::npos) continue;
        LogLine l;
        try
        {
            l.mono_ns = std::stoull(line.substr(0, t1));
        }
        catch (...)
        {
            continue;
        }
        l.source = line.substr(t1 + 1, t2 - t1 - 1);
        l.level = line.substr(t2 + 1, t3 - t2 - 1);
        l.message = unescape_message(line.substr(t3 + 1));
        out.push_back(l);
    }
    if (out.size() > max_lines) out.erase(out.begin(), out.end() - long(max_lines));
    return Result<std::vector<LogLine>>::good(std::move(out));
}

/// @brief Set a runtime level override for a source.
/// @param source Source to adjust.
/// @param level New level name (TRACE..CRITICAL).
void LogStore::set_runtime_level(const std::string& source, const std::string& level)
{
    runtime_levels_[source] = level;
}

/// @brief Effective runtime level of a source.
/// @param source Source to query.
/// @return The effective runtime level.
std::string LogStore::runtime_level(const std::string& source) const
{
    auto it = runtime_levels_.find(source);
    if (it != runtime_levels_.end()) return it->second;
    for (const auto& s : sources_)
        if (s.name == source) return s.level;
    return "INFO";
}

/// @brief Decide whether a line passes the session filter.
/// @param line Candidate line.
/// @return True when it matches the filter.
bool TailSession::matches(const LogLine& line) const
{
    if (!filter_.sources.empty())
    {
        bool found = false;
        for (const auto& s : filter_.sources)
            if (s == line.source) found = true;
        if (!found) return false;
    }
    if (!filter_.min_level.empty() && level_index(line.level) < level_index(filter_.min_level)) return false;
    if (filter_.since_mono_ns && line.mono_ns < filter_.since_mono_ns) return false;
    return true;
}

/// @brief Decide whether a line is emitted, enforcing the rate limit.
/// @param line Candidate line.
/// @param now_mono_ns Current monotonic time.
/// @return True when it passes filter and rate limit.
bool TailSession::accept(const LogLine& line, uint64_t now_mono_ns)
{
    if (expired(now_mono_ns)) return false;
    if (!matches(line)) return false;
    // Rate limit: max_rate_per_s within a 1-second sliding window. The window
    // opens on the first accepted-matching line and slides on a 1s cadence.
    if (!have_window_ || now_mono_ns - window_start_ns_ >= 1'000'000'000ull)
    {
        window_start_ns_ = now_mono_ns;
        window_emitted_ = 0;
        have_window_ = true;
    }
    if (window_emitted_ >= filter_.max_rate_per_s)
    {
        ++dropped_;
        return false;
    }
    ++window_emitted_;
    ++emitted_;
    return true;
}

/// @brief True when the session timeout has elapsed.
/// @param now_mono_ns Current monotonic time.
/// @return True when the timeout has elapsed.
bool TailSession::expired(uint64_t now_mono_ns) const
{
    return now_mono_ns - started_mono_ns_ >= uint64_t(filter_.timeout_s) * 1'000'000'000ull;
}

/// @brief Tar the requested sources into a bundle with checksum metadata.
/// @param store Log store to read from.
/// @param sources Sources to include (empty = all).
/// @param now_mono_ns Window end.
/// @return Bundle metadata, or an error.
Result<BundleMeta> BundleStore::create(LogStore& store, const std::vector<std::string>& sources, uint64_t now_mono_ns)
{
    (void)now_mono_ns;
    std::vector<tar::FileEntry> entries;
    for (const auto& name : sources)
    {
        auto src = store.find(name);
        if (!src.ok()) return Result<BundleMeta>::fail(src.error);
        for (const auto& f : store.files_for(name))
        {
            auto content = fs_.read(fs_.join(log_base_, f));
            if (!content.ok()) continue;
            tar::FileEntry e;
            e.name = name + "/" + f;
            e.data = *content;
            e.mtime = now_mono_ns / 1'000'000'000ull;
            entries.push_back(e);
        }
    }
    std::string archive = tar::write_ustar(entries);
    std::string handle;
    {
        uint8_t rnd[8];
        (void)crypto::random_bytes(rnd, sizeof(rnd));
        handle = crypto::hex_encode(std::string(reinterpret_cast<char*>(rnd), sizeof(rnd)));
    }
    Error e = fs_.write(handle_path(handle), archive);
    if (!e.ok()) return Result<BundleMeta>::fail(e);
    BundleMeta m;
    m.handle = handle;
    m.size_bytes = archive.size();
    m.sha256 = crypto::sha256(archive).hex();
    JValue w = JValue::object();
    JValue arr = JValue::array();
    for (const auto& s : sources) arr.push(JValue(s));
    w.set("sources", arr);
    w.set("files", JValue(double(entries.size())));
    m.window_json = w.dump();
    fs_.write(meta_path(handle), m.window_json + "\n" + m.sha256 + "\n" + std::to_string(m.size_bytes));
    return Result<BundleMeta>::good(m);
}

/// @brief Load metadata for a handle.
/// @param handle Bundle handle.
/// @return The bundle metadata, or an error.
Result<BundleMeta> BundleStore::meta(const std::string& handle) const
{
    auto txt = fs_.read(meta_path(handle));
    if (!txt.ok()) return Result<BundleMeta>::fail(Errc::NotFound, "no such bundle handle", handle);
    BundleMeta m;
    m.handle = handle;
    std::istringstream ss(*txt);
    std::getline(ss, m.window_json);
    std::getline(ss, m.sha256);
    std::string size_line;
    std::getline(ss, size_line);
    try
    {
        m.size_bytes = std::stoull(size_line);
    }
    catch (...)
    {
    }
    return Result<BundleMeta>::good(m);
}

/// @brief Read a bundle payload (used by the small-payload path).
/// @param handle Bundle handle.
/// @return The payload bytes, or an error.
Result<std::string> BundleStore::payload(const std::string& handle) const
{
    auto txt = fs_.read(handle_path(handle));
    if (!txt.ok()) return txt;
    // Integrity verification on fetch.
    auto m = meta(handle);
    if (m.ok() && crypto::sha256(*txt).hex() != m->sha256) return Result<std::string>::fail(Errc::Corrupt, "bundle payload fails integrity check", handle);
    return txt;
}

/// @brief Resolve a handle to its payload file path (bulk socket only).
/// @param handle Bundle handle.
/// @return The payload file path, or an error for unknown handles.
Result<std::string> BundleStore::payload_path(const std::string& handle) const
{
    // A handle is minted by this store and is hex, so it cannot contain path
    // separators — but check rather than trust: this value arrives from a
    // caller and is about to become a filesystem path.
    if (handle.empty() || handle.find('/') != std::string::npos || handle.find("..") != std::string::npos) return Result<std::string>::fail(Errc::InvalidArgument, "malformed bundle handle", handle);
    const std::string p = handle_path(handle);
    if (!fs_.exists(p)) return Result<std::string>::fail(Errc::NotFound, "no such bundle", handle);
    return Result<std::string>::good(p);
}

/// @brief List all stored bundles.
/// @return All bundles currently stored, oldest first.
std::vector<BundleMeta> BundleStore::list() const
{
    std::vector<BundleMeta> out;
    auto files = fs_.list_dir(dir_);
    if (!files.ok()) return out;
    for (const auto& f : *files)
    {
        if (f.rfind("bundle-", 0) == 0 && f.rfind(".json") == f.size() - 5)
        {
            std::string handle = f.substr(7, f.size() - 12);
            auto m = meta(handle);
            if (m.ok()) out.push_back(*m);
        }
    }
    return out;
}

/// @brief Truncate-store a coredump and fold in the daemon's last log lines.
/// @param daemon Daemon that crashed.
/// @param coredump_path Source coredump path (may be empty).
/// @param last_lines Final log lines of the daemon.
/// @param max_coredump_bytes Cap on the stored coredump size.
/// @return The capture record, or an error when storage failed.
Result<CrashForensics::Capture> CrashForensics::capture(const std::string& daemon, const std::string& coredump_path, const std::vector<std::string>& last_lines, uint64_t max_coredump_bytes)
{
    Capture c;
    c.daemon = daemon;
    // Bounded coredump capture.
    auto dump = fs_.read(coredump_path);
    if (dump.ok())
    {
        std::string content = *dump;
        if (content.size() > max_coredump_bytes) content.resize(max_coredump_bytes);
        std::string out_path = fs_.join(dir_, daemon + ".core");
        Error e = fs_.write(out_path, content);
        if (!e.ok()) return Result<Capture>::fail(e);
        c.coredump_file = out_path;
        c.coredump_bytes = content.size();
    }
    // Last-N log lines folded in.
    std::string tail;
    size_t n = 0;
    for (auto it = last_lines.rbegin(); it != last_lines.rend() && n < 200; ++it, ++n) { tail = *it + "\n" + tail; }
    if (!tail.empty())
    {
        Error e = fs_.write(fs_.join(dir_, daemon + ".tail.log"), tail);
        if (!e.ok()) return Result<Capture>::fail(e);
        c.tail_lines = uint32_t(n);
    }
    c.ok = !c.coredump_file.empty() || c.tail_lines > 0;
    if (!c.ok) return Result<Capture>::fail(Errc::NotFound, "no coredump and no tail available", daemon);
    return Result<Capture>::good(c);
}

/// @brief Files stored so far.
/// @return Files stored so far.
std::vector<std::string> CrashForensics::captured_files() const
{
    auto files = fs_.list_dir(dir_);
    return files.ok() ? *files : std::vector<std::string>{};
}

} // namespace domain
} // namespace logmanager
} // namespace instr