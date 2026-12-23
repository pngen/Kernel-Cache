// coordinator.cpp - a real OS cache-coordinator process.
// Accepts connections; each connection is handled in its own thread so worker
// registrations are processed even while one client is being served (this is
// what makes a post-restart worker usable mid-scenario without a race).
#include "kernelcache/kernelcache.hpp"
#include "kernelcache/distributed.hpp"
#include "dist_tcp.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <mutex>
#include <atomic>
#include <thread>
#include <set>
#include <unordered_map>
#include <utility>

using namespace kernelcache;

struct WorkerSlot { kc_socket_t fd = KC_INVALID_SOCKET; WorkerId id; WorkerBootId boot; };

static std::mutex g_wmtx;              // guards g_workers
static std::vector<WorkerSlot> g_workers;
// Serializes every write to a worker socket (build dispatch, epoch broadcast,
// register ack): frames are written in two parts and must never interleave.
static std::mutex g_dispatch_mtx;
static std::atomic<std::uint64_t> g_epoch{1};
static std::atomic<std::uint64_t> g_gen{1};
static KernelCache* g_cache = nullptr;
static std::mutex g_state_mtx;         // guards g_pending and g_built (shared by all connection threads)
static std::set<std::string> g_pending;   // canonical keys that missed and are awaiting a build
// What the workers have built. The artifact lives in the memory of the worker
// that built it, so its entry goes when that worker (boot) goes.
struct BuiltEntry { ArtifactId id; ArtifactGeneration gen; WorkerBootId boot; };
static std::unordered_map<std::string, BuiltEntry> g_built;

// A worker that does not answer for this long is dropped; it would hold up every
// build, registration and epoch roll.
static constexpr std::uint32_t kWorkerTimeoutMs = 60000;

static void forget_builds_of(const WorkerBootId& boot) {
  std::lock_guard<std::mutex> lk(g_state_mtx);
  for (auto it = g_built.begin(); it != g_built.end();) {
    if (it->second.boot.value == boot.value) it = g_built.erase(it); else ++it;
  }
}

// Forget a worker whose stream failed: close it so it is no longer dispatched
// to or reported as registered. Caller holds g_wmtx.
static void drop_worker_locked(kc_socket_t fd) {
  for (auto it = g_workers.begin(); it != g_workers.end(); ++it) {
    if (it->fd == fd) {
      dist::TcpConnection c; c.fd = fd; c.close();
      forget_builds_of(it->boot);
      g_workers.erase(it);
      return;
    }
  }
}

static bool dispatch_build(const std::string& kh, const std::vector<std::uint8_t>& keycan, const std::string& src,
                           const std::string& ns, const std::string& arch, DistAuthority auth,
                           RequestId rid, ArtifactId& oid, ArtifactGeneration& ogen,
                           std::uint32_t& errc, std::string& errm) {
  std::lock_guard<std::mutex> dlk(g_dispatch_mtx);
  WorkerSlot w;
  {
    std::lock_guard<std::mutex> lk(g_wmtx);
    for (auto& s : g_workers) {
      if (s.fd != KC_INVALID_SOCKET && s.boot.value == auth.boot.value) { w = s; break; }
    }
    if (w.fd == KC_INVALID_SOCKET) {
      for (auto& s : g_workers) { if (s.fd != KC_INVALID_SOCKET) { w = s; break; } }
    }
  }
  if (w.fd == KC_INVALID_SOCKET) { errc = static_cast<std::uint32_t>(ErrorCode::NotSupported); errm = "no worker"; return false; }
  dist::TcpConnection c; c.fd = w.fd;
  // A client that names no worker leaves the choice to the coordinator. One that
  // names a worker which is gone is refused by the worker as stale.
  if (auth.boot.value == WorkerBootId{}.value) { auth.worker = w.id; auth.boot = w.boot; }
  auto req = encode_build_request(auth, rid, keycan, src, ns, arch);
  std::uint16_t t; std::vector<std::uint8_t> pl;
  RequestId rr;
  // Without a well-formed answer to this very request the stream is out of step.
  if (!c.write_frame(static_cast<std::uint16_t>(DistMsgType::BuildReq), req) ||
      !c.read_frame(t, pl) || t != static_cast<std::uint16_t>(DistMsgType::BuildResp) ||
      !decode_build_response(pl, rr, oid, ogen, errc, errm).ok() || !(rr == rid)) {
    std::lock_guard<std::mutex> lk(g_wmtx);
    drop_worker_locked(w.fd);
    return false;
  }
  if (errc != 0) return false;
  // Still under g_dispatch_mtx: the worker cannot be replaced before this is noted.
  std::lock_guard<std::mutex> slk(g_state_mtx);
  g_built[kh] = {oid, ogen, w.boot};
  return true;
}

// Serve one client connection: process its frames until it closes.
static void serve_client(dist::TcpConnection conn, std::uint16_t first_type, std::vector<std::uint8_t> first_payload) {
  std::uint16_t type = first_type;
  std::vector<std::uint8_t> payload = std::move(first_payload);
  for (;;) {
    if (type == static_cast<std::uint16_t>(DistMsgType::RollEpoch)) {
      // A malformed roll is ignored, and the epoch never moves backwards: an
      // older epoch would make previously fenced authority current again.
      CoordinatorEpoch e;
      if (decode_roll_epoch(payload, e)) {
        std::lock_guard<std::mutex> dlk(g_dispatch_mtx);
        if (e.value >= g_epoch.load()) {
          g_epoch.store(e.value); g_gen.store(e.value);
          std::lock_guard<std::mutex> lk(g_wmtx);
          auto rf = encode_roll_epoch(e);
          for (auto it = g_workers.begin(); it != g_workers.end();) {
            dist::TcpConnection wc; wc.fd = it->fd;
            if (it->fd != KC_INVALID_SOCKET && wc.write_frame(static_cast<std::uint16_t>(DistMsgType::RollEpoch), rf)) { ++it; continue; }
            wc.close();
            forget_builds_of(it->boot);
            it = g_workers.erase(it);
          }
        }
      }
    } else if (type == static_cast<std::uint16_t>(DistMsgType::LookupReq)) {
      RequestId rid; std::string op; std::vector<std::uint8_t> keycan; std::string ns; std::uint8_t tier;
      auto auth = decode_lookup_request(payload, rid, op, keycan, ns, tier);
      std::uint8_t outcome = 0x0B; ArtifactId id; ArtifactGeneration gen; std::uint8_t compat = 0;
      if (!auth) outcome = 0x0C;
      else if (auth.value().epoch.value != g_epoch.load()) outcome = 0x0D;
      else if (auth.value().cache_gen.value != g_gen.load()) outcome = 0x0E;
      else {
        auto k = KernelCompatibilityKey::from_canonical(std::span<const std::uint8_t>(keycan.data(), keycan.size()));
        if (!k) outcome = 0x0C;
        else {
          KernelLookupRequest req; req.key = k.value(); req.device.vendor = DeviceVendor::CPU;
          req.desired_tier = ResidencyTier::HostResident; req.allow_miss_build = false; req.namespace_ = ns;
          auto lk = g_cache->lookup(req);
          std::string kh = k.value().digest_hex();
          const bool cache_hit = lk.ok() && lk.value().is_hit();
          bool built = false, claimed = false;
          {
            // Connection threads share these maps. Claiming the pending entry
            // (erase) under the lock lets exactly one connection dispatch it.
            std::lock_guard<std::mutex> slk(g_state_mtx);
            auto bit = g_built.find(kh);
            if (bit != g_built.end()) { id = bit->second.id; gen = bit->second.gen; built = true; }
            else if (!cache_hit) {
              if (g_pending.erase(kh)) claimed = true;
              else g_pending.insert(kh);
            }
          }
          if (built) { outcome = 0x00; compat = 1; }
          else if (cache_hit) { id = *lk.value().artifact; gen = *lk.value().generation; outcome = 0x00; compat = 1; }
          else if (claimed) {
            DistAuthority wa = *auth;
            ArtifactId bid; ArtifactGeneration bgen; std::uint32_t berr = 0; std::string bemsg;
            bool ok = dispatch_build(kh, keycan, std::string(), ns, k.value().arch, wa, rid, bid, bgen, berr, bemsg);
            if (ok) {
              id = bid; gen = bgen; outcome = 0x00; compat = 1;
            } else { outcome = 0x0F; }
          } else { outcome = 0x0B; }
        }
      }
      auto resp = encode_lookup_response(rid, outcome, id, gen, compat);
      conn.write_frame(static_cast<std::uint16_t>(DistMsgType::LookupResp), resp);
    } else if (type == static_cast<std::uint16_t>(DistMsgType::QueryWorkers)) {
      std::vector<std::uint64_t> boots;
      { std::lock_guard<std::mutex> lk(g_wmtx); for (auto& s : g_workers) if (s.fd != KC_INVALID_SOCKET) boots.push_back(s.boot.value.hi()); }
      auto resp = encode_query_workers_resp(boots);
      conn.write_frame(static_cast<std::uint16_t>(DistMsgType::QueryWorkersResp), resp);
    } else if (type == static_cast<std::uint16_t>(DistMsgType::Shutdown)) { conn.close(); break; }
    if (!conn.read_frame(type, payload)) break;
  }
  conn.close();
}

// Handle a single accepted connection (worker registration or client session).
static void handle_conn(kc_socket_t sock) {
  dist::TcpConnection conn; conn.fd = sock;
  std::uint16_t type; std::vector<std::uint8_t> payload;
  if (!conn.read_frame(type, payload)) { conn.close(); return; }
  if (type == static_cast<std::uint16_t>(DistMsgType::Register_W)) {
    CacheGeneration g;
    auto reg = decode_register(payload, g);
    if (!reg) { conn.close(); return; }
    WorkerId wid = reg.value().first; WorkerBootId boot = reg.value().second;
    // Ack before the slot is published, serialized with dispatch and epoch
    // rolls: no BuildReq or RollEpoch frame can precede or interleave with the
    // RegisterAck, and the acked epoch is still current when the slot appears.
    std::lock_guard<std::mutex> dlk(g_dispatch_mtx);
    dist::TcpConnection ackconn; ackconn.fd = sock;
    ackconn.set_timeout_ms(kWorkerTimeoutMs);
    auto ack = encode_register_ack(CoordinatorEpoch(g_epoch.load()), wid, 1);
    if (!ackconn.write_frame(static_cast<std::uint16_t>(DistMsgType::RegisterAck_C), ack)) { conn.close(); return; }
    {
      std::lock_guard<std::mutex> lk(g_wmtx);
      // A restarted worker (same WorkerId, new boot) replaces its old
      // registration instead of leaving the dead socket registered.
      for (auto it = g_workers.begin(); it != g_workers.end();) {
        if (it->id == wid) { dist::TcpConnection old; old.fd = it->fd; old.close(); forget_builds_of(it->boot); it = g_workers.erase(it); }
        else ++it;
      }
      g_workers.push_back({sock, wid, boot});
    }

    // Thread exits; the socket stays open and is owned by g_workers for dispatch.
    return;
  }
  serve_client(conn, type, std::move(payload));
}

int main(int argc, char** argv) {
  if (argc < 3) { std::fprintf(stderr, "usage: coordinator <port> <cacheRoot>\n"); return 2; }
  std::uint16_t port = static_cast<std::uint16_t>(std::atoi(argv[1]));
  KernelCacheConfig cfg; cfg.persistence_root = argv[2]; cfg.persistence_enabled = true;
  KernelCache cache(cfg); cache.use_builtin_backends();
  g_cache = &cache;
  if (auto r = cache.recover(); !r) std::fprintf(stderr, "coord: recovery failed: %s\n", r.error().message().c_str());
  dist::TcpListener listen;
  if (!listen.listen(port)) { std::fprintf(stderr, "coord: bind failed\n"); return 3; }
  std::fprintf(stderr, "coord: listening port=%u\n", port);
  for (;;) {
    auto sock = listen.accept();
    if (sock == KC_INVALID_SOCKET) continue;
    std::thread(handle_conn, sock).detach();
  }
  return 0;
}