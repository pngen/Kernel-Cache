#define _CRT_SECURE_NO_WARNINGS
// kc.cpp - the KernelCache command-line interface. Every command is backed by a
// real library call; none are stubs.
#include "kernelcache/kernelcache.hpp"
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <fstream>
#include <sstream>
#include <random>
#include <chrono>
#include <exception>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

using namespace kernelcache;

static void usage() {
  std::printf("kc - KernelCache command line\n\n"
    "  put <op> <shape> <file|->         publish artifact bytes from a file (or stdin)\n"
    "  build <op> <shape>                build (compile) an artifact\n"
    "  lookup <op> <shape>               lookup and print hit/miss\n"
    "  validate <op> <shape>             validate an artifact\n"
    "  load <op> <shape> [device]        load an artifact to a residency tier\n"
    "  unload <op> <shape>               unload an artifact\n"
    "  execute <op> <shape>              execute the cached kernel\n"
    "  invalidate <op> <shape>           invalidate by operation\n"
    "  evict <id>                        evict an artifact by 32-hex id\n"
    "  pin <id>                          pin an artifact\n"
    "  unpin <id>                        unpin an artifact\n"
    "  list [state]                      list artifacts\n"
    "  inspect <id>                      inspect an artifact\n"
    "  stats                             print stats\n"
    "  snapshot                          print a snapshot\n"
    "  explain <id>                      print an explain report\n"
    "  recover                          run persistence recovery\n"
    "  bench <n>                        micro-benchmark n lookups\n"
    "The coordinator and the workers are the programs kc_coordinator and kc_worker.\n");
}

static KernelCompatibilityKey make_key(const std::string& op, std::int64_t shape) {
  KernelCompatibilityKey k;
  k.operation = op; k.artifact_format = "kc-synth";
  k.vendor = DeviceVendor::CPU; k.family = AcceleratorFamily::CPU; k.arch = "x86_64";
  k.runtime_backend = "cpu-synth"; k.compiler_name = "msvc"; k.compiler_version_major = 19; k.compiler_version_minor = 44;
  k.abi_name = "kc-synth-1.0"; k.abi_version = 1; k.kernel_interface_signature = "void(float*,const float*,uint64)";
  k.dtypes = {Datatype::F32}; k.layouts = {TensorLayout::RowMajor}; k.rank = 1; k.shape = {shape};
  k.alignment_bytes = 16; k.block_x = 256; k.launch_abi = "grid-block"; k.finalize();
  return k;
}

// A shape is a positive whole number.
static bool parse_shape(const char* s, std::int64_t& out) {
  if (*s < '0' || *s > '9') return false;
  char* end = nullptr;
  errno = 0;
  out = std::strtoll(s, &end, 10);
  return *end == '\0' && errno == 0 && out > 0;
}

// Reads an artifact file, or stdin for "-".
static bool read_bytes(const char* path, std::vector<std::uint8_t>& out) {
  const bool from_stdin = std::strcmp(path, "-") == 0;
#ifdef _WIN32
  if (from_stdin) (void)_setmode(_fileno(stdin), _O_BINARY);
#endif
  std::FILE* f = from_stdin ? stdin : std::fopen(path, "rb");
  if (!f) return false;
  std::uint8_t buf[65536];
  for (std::size_t n; (n = std::fread(buf, 1, sizeof(buf), f)) > 0;) out.insert(out.end(), buf, buf + n);
  const bool ok = std::ferror(f) == 0;
  if (!from_stdin) std::fclose(f);
  return ok;
}

static int run(int argc, char** argv) {
  if (argc < 2) { usage(); return 2; }
  std::string cmd = argv[1];
  for (const char* c : {"put", "build", "lookup", "validate", "load", "unload", "execute", "invalidate"}) {
    std::int64_t shape = 0;
    if (cmd == c && argc >= 4 && !parse_shape(argv[3], shape)) { std::fprintf(stderr, "bad shape: %s\n", argv[3]); return 2; }
  }
  std::string root = getenv("KC_ROOT") ? getenv("KC_ROOT") : (std::string(getenv("TEMP") ? getenv("TEMP") : ".") + "/kc_cli");
  KernelCacheConfig cfg; cfg.persistence_root = root; cfg.persistence_enabled = true;
  KernelCache cache(cfg); cache.use_builtin_backends();
  // Every command works on what the earlier ones stored.
  if (cmd != "recover") {
    if (auto r = cache.recover(); !r) { std::fprintf(stderr, "recovery failed: %s\n", r.error().message().c_str()); return 1; }
  }

  if (cmd == "put" && argc >= 5) {
    KernelLookupRequest req; req.key = make_key(argv[2], std::atoll(argv[3])); req.device.vendor = DeviceVendor::CPU;
    StoredArtifact sa;
    if (!read_bytes(argv[4], sa.bytes)) { std::printf("put failed: cannot read %s\n", argv[4]); return 1; }
    ArtifactDescriptor desc; desc.key = req.key; desc.format = "kc-synth"; desc.backend = "cpu-synth";
    auto id = cache.put(desc, sa.bytes);
    if (!id) { std::printf("put failed: %s\n", id.error().message().c_str()); return 1; }
    // Only a validated artifact is stored: recovery trusts what is in the store.
    auto v = cache.validate(req, id.value());
    if (!v || !v.value().all_passed()) {
      std::printf("put failed: %s\n", v ? v.value().backend_reason.c_str() : v.error().message().c_str());
      return 1;
    }
    auto d = cache.inspect(id.value());
    if (!d) { std::printf("put failed: %s\n", d.error().message().c_str()); return 1; }
    sa.id = d.value().id; sa.generation = d.value().generation; sa.key = d.value().key; sa.format = d.value().format;
    sa.provenance.producer = "cpu-synth";
    sa.sizes.artifact_bytes = sa.sizes.host_bytes = sa.sizes.storage_bytes = sa.bytes.size();
    FilePersistenceStore store;
    auto r = store.open(root);
    if (r) r = store.put(sa);
    std::printf(r ? "put id=%s\n" : "put failed: %s\n", r ? sa.id.str().c_str() : r.error().message().c_str());
    return r ? 0 : 1;
  }
  if (cmd == "build" && argc >= 4) {
    auto key = make_key(argv[2], std::atoll(argv[3]));
    KernelLookupRequest req; req.key = key; req.device.vendor = DeviceVendor::CPU;
    req.desired_tier = ResidencyTier::HostResident; req.allow_miss_build = true;
    auto d = cache.build(req);
    if (d.ok()) std::printf("built id=%s gen=%llu\n", d.value().id.str().c_str(), (unsigned long long)d.value().generation.value);
    else std::printf("build failed: %s\n", d.error().message().c_str());
    return d.ok() ? 0 : 1;
  }
  if (cmd == "lookup" && argc >= 4) {
    auto key = make_key(argv[2], std::atoll(argv[3]));
    KernelLookupRequest req; req.key = key; req.device.vendor = DeviceVendor::CPU;
    req.desired_tier = ResidencyTier::HostResident; req.allow_miss_build = true;
    auto r = cache.lookup(req);
    if (r) std::printf("outcome=%s artifact=%s gen=%llu\n",
      lookup_outcome_name(r.value().outcome),
      r.value().artifact ? r.value().artifact->str().c_str() : "-",
      r.value().generation ? (unsigned long long)r.value().generation->value : 0);
    else std::printf("lookup error: %s\n", r.error().message().c_str());
    return r ? 0 : 1;
  }
  if (cmd == "validate" && argc >= 4) {
    auto key = make_key(argv[2], std::atoll(argv[3]));
    KernelLookupRequest req; req.key = key; req.device.vendor = DeviceVendor::CPU;
    auto l = cache.acquire(req);
    if (!l) { std::printf("validate failed: %s\n", l.error().message().c_str()); return 1; }
    auto v = cache.validate(req, l.value().artifact_id());
    l.value().release();
    if (!v) { std::printf("validate failed: %s\n", v.error().message().c_str()); return 1; }
    std::printf("valid=%d reason=%s\n", v.value().all_passed(), v.value().backend_reason.c_str());
    return v.value().all_passed() ? 0 : 1;
  }
  if (cmd == "load" && argc >= 4) {
    auto key = make_key(argv[2], std::atoll(argv[3]));
    KernelLookupRequest req; req.key = key; req.device.vendor = DeviceVendor::CPU;
    req.desired_tier = ResidencyTier::DeviceResident; req.allow_miss_build = true;
    auto l = cache.acquire(req);
    if (l.ok()) { std::printf("loaded id=%s tier=%d\n", l.value().artifact_id().str().c_str(), (int)l.value().residency()); l.value().release(); }
    else std::printf("load failed: %s\n", l.error().message().c_str());
    return l ? 0 : 1;
  }
  if (cmd == "unload" && argc >= 4) {
    auto key = make_key(argv[2], std::atoll(argv[3]));
    KernelLookupRequest req; req.key = key; req.device.vendor = DeviceVendor::CPU; req.desired_tier = ResidencyTier::HostResident; req.allow_miss_build = true;
    auto l = cache.acquire(req);
    if (!l) { std::printf("unload failed: %s\n", l.error().message().c_str()); return 1; }
    const ArtifactId id = l.value().artifact_id();
    l.value().release();   // a leased artifact stays loaded
    auto r = cache.unload(id);
    std::printf("unloaded: %s\n", r ? "ok" : r.error().message().c_str());
    return r ? 0 : 1;
  }
  if (cmd == "execute" && argc >= 4) {
    std::uint64_t n = static_cast<std::uint64_t>(std::atoll(argv[3]));
    auto key = make_key(argv[2], (std::int64_t)n);
    KernelLookupRequest req; req.key = key; req.device.vendor = DeviceVendor::CPU;
    req.desired_tier = ResidencyTier::DeviceResident; req.allow_miss_build = true;
    auto l = cache.acquire(req);
    if (!l.ok()) { std::printf("execute acquire: %s\n", l.error().message().c_str()); return 1; }
    auto h = cache.load(l.value().artifact_id());
    if (!h) { std::printf("execute load: %s\n", h.error().message().c_str()); return 1; }
    std::vector<float> a(n), b(n), out(n);
    for (std::uint64_t i = 0; i < n; ++i) { a[i] = 1.0f; b[i] = 2.0f; }
    float* args[] = { a.data(), b.data(), out.data() };
    auto r = cache.execute(h.value(), const_cast<float**>(args), 3 * sizeof(void*));
    std::printf("execute: %s out0=%.2f\n", r ? "ok" : r.error().message().c_str(), out[0]);
    l.value().release();
    return r ? 0 : 1;
  }
  if (cmd == "invalidate" && argc >= 4) {
    InvalidationRequest ir; ir.target = InvalidationTarget::Operation; ir.operation = argv[2];
    auto r = cache.invalidate(ir);
    if (r) std::printf("invalidated %u artifacts\n", r.value().empty() ? 0 : r.value()[0].affected);
    else std::printf("invalidate: %s\n", r.error().message().c_str());
    return r ? 0 : 1;
  }
  if (cmd == "evict" && argc >= 3) {
    auto id = StrongId128::parse(argv[2]);
    if (!id) { std::printf("bad id\n"); return 1; }
    auto r = cache.evict(ArtifactId(id.value().hi(), id.value().lo()), false);
    std::printf("evict: %s\n", r ? "ok" : r.error().message().c_str());
    return r ? 0 : 1;
  }
  if ((cmd == "pin" || cmd == "unpin") && argc >= 3) {
    auto id = StrongId128::parse(argv[2]);
    if (!id) { std::printf("bad id\n"); return 1; }
    const ArtifactId aid(id.value().hi(), id.value().lo());
    auto r = cmd == "pin" ? cache.pin(aid) : cache.unpin(aid);
    if (r) std::printf("%sned\n", cmd.c_str()); else std::printf("%s: %s\n", cmd.c_str(), r.error().message().c_str());
    return r ? 0 : 1;
  }
  if (cmd == "list") {
    auto r = cache.list();
    if (r) for (auto& d : r.value()) std::printf("%s gen=%llu op=%s state=%s\n", d.id.str().c_str(), (unsigned long long)d.generation.value, d.key.operation.c_str(), artifact_state_name(d.validation.all_passed() ? ArtifactState::Valid : ArtifactState::Corrupt));
    return 0;
  }
  if (cmd == "inspect" && argc >= 3) {
    auto id = StrongId128::parse(argv[2]);
    if (!id) { std::printf("bad id\n"); return 1; }
    auto d = cache.inspect(ArtifactId(id.value().hi(), id.value().lo()));
    if (d) std::printf("id=%s op=%s format=%s backend=%s valid=%d\n", d.value().id.str().c_str(), d.value().key.operation.c_str(), d.value().format.c_str(), d.value().backend.c_str(), d.value().validation.all_passed());
    else std::printf("inspect: %s\n", d.error().message().c_str());
    return d ? 0 : 1;
  }
  if (cmd == "stats") {
    auto s = cache.stats();
    std::printf("lookups=%llu hits=%llu misses=%llu builds=%llu dedup=%llu invalidations=%llu evictions=%llu reloads=%llu hit_ratio=%.3f\n",
      (unsigned long long)s.lookups, (unsigned long long)(s.exact_hits+s.compatible_hits+s.host_hits+s.device_hits+s.persistent_hits),
      (unsigned long long)s.misses, (unsigned long long)s.builds, (unsigned long long)s.build_dedup,
      (unsigned long long)s.invalidations, (unsigned long long)s.evictions, (unsigned long long)s.reloads, s.hit_ratio());
    return 0;
  }
  if (cmd == "snapshot") {
    auto s = cache.snapshot();
    std::printf("artifacts=%llu host_bytes=%llu device_bytes=%llu persistent_bytes=%llu cache_gen=%llu\n",
      (unsigned long long)s.artifact_count, (unsigned long long)s.host_resident_bytes,
      (unsigned long long)s.device_resident_bytes, (unsigned long long)s.persistent_bytes, (unsigned long long)s.cache_generation);
    return 0;
  }
  if (cmd == "explain" && argc >= 3) {
    auto id = StrongId128::parse(argv[2]);
    if (!id) { std::printf("bad id\n"); return 1; }
    auto e = cache.explain(ArtifactId(id.value().hi(), id.value().lo()));
    std::printf("%s\n", e.text.c_str());
    return e.ok ? 0 : 1;
  }
  if (cmd == "recover") {
    std::vector<std::string> rejected, orphans;
    auto r = cache.recover(&rejected, &orphans);
    if (!r) { std::printf("recovery failed: %s\n", r.error().message().c_str()); return 1; }
    std::printf("recovered=%llu rejected=%u orphans=%u\n", (unsigned long long)r.value(), (unsigned)rejected.size(), (unsigned)orphans.size());
    return 0;
  }
  if (cmd == "bench" && argc >= 3) {
    int n = std::atoi(argv[2]);
    auto key = make_key("vec_add", 4096);
    KernelLookupRequest req; req.key = key; req.device.vendor = DeviceVendor::CPU;
    req.desired_tier = ResidencyTier::HostResident; req.allow_miss_build = true;
    (void)cache.acquire(req);
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < n; ++i) { auto r = cache.lookup(req); (void)r; }
    auto t1 = std::chrono::steady_clock::now();
    double ms = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count() / 1000.0;
    std::printf("bench: %d lookups in %.3f ms (%.0f lookups/s)\n", n, ms, n / (ms / 1000.0));
    return 0;
  }
  usage();
  return 2;
}

int main(int argc, char** argv) {
  try { return run(argc, argv); }
  catch (const std::exception& e) { std::fprintf(stderr, "kc: %s\n", e.what()); return 1; }
}