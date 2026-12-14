#define _1GB (1ULL * 1024 * 1024 * 1024)

#include <arpa/inet.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <dirent.h>
#include <functional>
#include <string>
#include <string_view>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <vector>

static const char *tls_cert;
static const char *tls_key;
static const char *tls_chain;
static struct in6_addr serverAddress = {};
static struct in6_addr localAddress = {};
// One per path: path i's socket binds address i. A server has one address,
// repeated for every path.
static std::vector<struct in6_addr> pathLocalAddresses;

#include "perf.services.h"

struct BenchmarkForceWorkModeScope {
  bool previous = false;

  BenchmarkForceWorkModeScope()
      : previous(benchmarkForceWorkMode)
  {
    benchmarkForceWorkMode = true;
  }

  ~BenchmarkForceWorkModeScope()
  {
    benchmarkForceWorkMode = previous;
  }
};

constexpr static uint64_t defaultTestBytes = _1GB;

static const char *benchmarkLibrary(void)
{
#ifdef PICOPERF
  return "picoquic";
#endif
#ifdef TCPPERF
  return "tcp_tls";
#endif
#ifdef TQUICPERF
  return "tquic";
#endif
#ifdef XQUICPERF
  return "xquic";
#endif
#ifdef NOQPERF
  return "noq";
#endif
}

[[maybe_unused]] static const char *benchmarkCommonUdpGsoFeature(void)
{
  return benchmarkUdpGsoEnabled() ? "common_cpp" : "off";
}

[[maybe_unused]] static const char *benchmarkCommonUdpGroFeature(void)
{
  return benchmarkUdpGroEnabled() ? "on" : "off";
}

static const char *benchmarkAdapterFeatures(void)
{
#ifndef PICOPERF
  static thread_local char features[512];
#endif
#ifdef PICOPERF
  return benchmarkPicoquicAdapterFeatures();
#endif
#ifdef TCPPERF
  snprintf(features, sizeof(features),
           "cc=%s_requested|nodelay=on|quickack=on|partial_write=on",
           benchmarkCongestionControllerLabel());
  return features;
#endif
#ifdef TQUICPERF
  snprintf(features, sizeof(features),
           "cc=%s|pacing=on|pmtud=off|send_batch=150|max_conns=server_connections|tls_sigalgs=explicit|udp_gso=%s|udp_gro=%s",
           benchmarkCongestionControllerLabel(), benchmarkCommonUdpGsoFeature(), benchmarkCommonUdpGroFeature());
  return features;
#endif
#ifdef XQUICPERF
  snprintf(features, sizeof(features),
           "cc=%s|pacing=on|sendmmsg=%s|cid_len=12|qlog=off|tls_sigalgs=ssl_ctx_wrap|tls_verify=config_chain_preflight|udp_gso=%s|udp_gro=%s",
           benchmarkCongestionControllerLabel(),
           "on",
           benchmarkCommonUdpGsoFeature(),
           benchmarkCommonUdpGroFeature());
  return features;
#endif
#ifdef NOQPERF
  snprintf(features, sizeof(features),
           "cc=%s|sans_io=noq-proto|cpp_networkhub=on|udp_gso=%s|udp_gro=%s|runtime=none",
           benchmarkCongestionControllerLabel("bbr3"), benchmarkCommonUdpGsoFeature(), benchmarkCommonUdpGroFeature());
  return features;
#endif
}

static const char *multipathStatus(double minimumShare)
{
  const char *status = "all_paths_used";
  if (minimumShare <= 0.0)
  {
    status = "path_unused";
  }
  else if (minimumShare < benchmarkPathMinimumByteShare)
  {
    status = "path_below_share";
  }
  return status;
}

// Why a multipath row cannot run, or nullptr. Every QUIC adapter in this
// tree supports multipath, and multipath is wired for the scenarios that run
// one connection per thread.
static const char *multipathUnsupportedReason(void)
{
  const char *reason = nullptr;
#ifdef TCPPERF
  if (benchmarkPathCount > 1)
  {
    reason = "requires_multipath_adapter";
  }
#endif
  if (reason == nullptr && benchmarkPathCount > 1 &&
      (benchmarkIsResumptionScenario() || benchmarkIsConnect() || benchmarkIsIdleFootprint()))
  {
    reason = "multipath_not_wired_for_scenario";
  }
  return reason;
}

// The path fields of a client result line; minimumShare is the smallest path
// share over all client threads.
static std::string clientResultPathFields(double minimumShare, uint64_t windowStartSpreadUs)
{
  char fields[160];
  if (benchmarkPathCount <= 1)
  {
    snprintf(fields, sizeof(fields), "paths=%u ", benchmarkPathCount);
  }
  else
  {
    snprintf(fields, sizeof(fields),
             "paths=%u path_settle_us=%" PRIu64 " multipath_status=%s minimum_path_share=%.6f window_start_spread_us=%" PRIu64 " ",
             benchmarkPathCount, benchmarkPathSettleUs, multipathStatus(minimumShare), minimumShare, windowStartSpreadUs);
  }
  return fields;
}

static uint64_t envU64(const char *name, uint64_t fallback)
{
  const char *value = getenv(name);
  if (value == nullptr || value[0] == '\0')
  {
    return fallback;
  }

  errno = 0;
  char *end = nullptr;
  uint64_t parsed = strtoull(value, &end, 10);

  if (errno != 0 || end == value || *end != '\0' || value[0] == '-')
  {
    fprintf(stderr, "%s must be an unsigned integer\n", name);
    exit(2);
  }

  return parsed == 0 ? fallback : parsed; // 0 selects the default
}

static bool envFlag(const char *name, bool fallback)
{
  const char *value = getenv(name);
  if (value == nullptr || value[0] == '\0')
  {
    return fallback;
  }
  if (strcmp(value, "1") == 0 || strcmp(value, "true") == 0 ||
      strcmp(value, "yes") == 0 || strcmp(value, "on") == 0)
  {
    return true;
  }
  if (strcmp(value, "0") == 0 || strcmp(value, "false") == 0 ||
      strcmp(value, "no") == 0 || strcmp(value, "off") == 0)
  {
    return false;
  }
  fprintf(stderr, "%s must be 0 or 1\n", name);
  exit(2);
}

static uint16_t envPort(const char *name, uint16_t fallback)
{
  uint64_t parsed = envU64(name, fallback);
  if (parsed > 65'535)
  {
    fprintf(stderr, "%s must be <= 65535\n", name);
    exit(2);
  }
  return static_cast<uint16_t>(parsed);
}

static uint16_t envPortAllowZero(const char *name, uint16_t fallback)
{
  const char *value = getenv(name);
  if (value == nullptr || value[0] == '\0')
  {
    return fallback;
  }

  errno = 0;
  char *end = nullptr;
  uint64_t parsed = strtoull(value, &end, 10);
  if (errno != 0 || end == value || *end != '\0' || parsed > 65'535)
  {
    fprintf(stderr, "%s must be an integer in [0, 65535]\n", name);
    exit(2);
  }
  return static_cast<uint16_t>(parsed);
}

static bool parseBenchmarkScenario(std::string_view value, BenchmarkScenario& scenario)
{
  if (value == "download")
  {
    scenario = BenchmarkScenario::download;
    return true;
  }
  if (value == "upload")
  {
    scenario = BenchmarkScenario::upload;
    return true;
  }
  if (value == "connect")
  {
    scenario = BenchmarkScenario::connect;
    return true;
  }
  if (value == "reqresp")
  {
    scenario = BenchmarkScenario::reqresp;
    return true;
  }
  if (value == "stream_churn")
  {
    scenario = BenchmarkScenario::stream_churn;
    return true;
  }
  if (value == "multistream_download")
  {
    scenario = BenchmarkScenario::multistream_download;
    return true;
  }
  if (value == "multistream_upload")
  {
    scenario = BenchmarkScenario::multistream_upload;
    return true;
  }
  if (value == "bidi")
  {
    scenario = BenchmarkScenario::bidi;
    return true;
  }
  if (value == "small_payload_pps")
  {
    scenario = BenchmarkScenario::small_payload_pps;
    return true;
  }
  if (value == "loss_recovery")
  {
    scenario = BenchmarkScenario::loss_recovery;
    return true;
  }
  if (value == "flow_control")
  {
    scenario = BenchmarkScenario::flow_control;
    return true;
  }
  if (value == "resumed_connect")
  {
    scenario = BenchmarkScenario::resumed_connect;
    return true;
  }
  if (value == "zero_rtt_reqresp")
  {
    scenario = BenchmarkScenario::zero_rtt_reqresp;
    return true;
  }
  if (value == "datagram")
  {
    scenario = BenchmarkScenario::datagram;
    return true;
  }
  if (value == "idle_footprint")
  {
    scenario = BenchmarkScenario::idle_footprint;
    return true;
  }
  if (value == "close_reset_cleanup")
  {
    scenario = BenchmarkScenario::close_reset_cleanup;
    return true;
  }

  return false;
}

static void usage(const char *argv0)
{
  fprintf(stderr, "usage: %s <server|client> <syscall|iouring> <any|loopback|ipv6> [scenario]\n", argv0);
  fprintf(stderr, "scenarios: download upload connect reqresp stream_churn multistream_download multistream_upload bidi small_payload_pps loss_recovery flow_control resumed_connect zero_rtt_reqresp datagram idle_footprint close_reset_cleanup\n");
}

static const char *benchmarkNetworkLabel(std::string_view requested)
{
  if (requested == "iouring")
  {
    return requested.data();
  }
  return "syscall";
}

static const char *envString(const char *name, const char *fallback)
{
  const char *value = getenv(name);
  return (value == nullptr || value[0] == '\0') ? fallback : value;
}

static BenchmarkMeasureMode benchmarkMeasureModeFromEnv(void)
{
  const char *mode = envString("QUICPERF_MEASURE_MODE", "work");
  if (strcmp(mode, "duration") == 0)
  {
    return BenchmarkMeasureMode::duration;
  }
  if (strcmp(mode, "work") != 0)
  {
    fprintf(stderr, "QUICPERF_MEASURE_MODE must be work or duration\n");
    exit(2);
  }
  return BenchmarkMeasureMode::work;
}

static uint64_t steadyNowUs(void)
{
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

static bool tlsVerifyModeIsKnown(const char *mode)
{
  return strcmp(mode, "disabled") == 0 || strcmp(mode, "peer") == 0 || strcmp(mode, "chain") == 0;
}

static bool parseBenchmarkAddress(const char *value, struct in6_addr& address)
{
  if (strcmp(value, "any") == 0)
  {
    address = in6addr_any;
    return true;
  }
  if (strcmp(value, "loopback") == 0)
  {
    address = in6addr_loopback;
    return true;
  }
  return inet_pton(AF_INET6, value, &address) == 1;
}

static bool parseBenchmarkAddressList(std::string_view text, std::vector<struct in6_addr>& addresses)
{
  bool ok = true;
  bool more = true;
  addresses.clear();
  while (ok && more)
  {
    const size_t comma = text.find(',');
    const std::string item(text.substr(0, comma));
    struct in6_addr address = {};
    ok = parseBenchmarkAddress(item.c_str(), address);
    addresses.push_back(address);
    more = comma != std::string_view::npos;
    text.remove_prefix(more ? comma + 1 : text.size());
  }
  return ok;
}

static uint64_t benchmarkBdpWindowBytes(void)
{
  if (benchmarkPathRttUs == 0 || benchmarkPathMaxRateBps == 0)
  {
    return benchmarkDefaultConnectionWindow;
  }

  const uint64_t bdpBytes = ((benchmarkPathMaxRateBps * benchmarkPathRttUs) + 7'999'999ULL) / 8'000'000ULL;
  const uint64_t minWindow = 1ULL * 1024ULL * 1024ULL;
  const uint64_t maxWindow = 512ULL * 1024ULL * 1024ULL;
  return std::clamp<uint64_t>(bdpBytes * 4ULL, minWindow, maxWindow);
}

static void applyBenchmarkBdpWindowProfile(void)
{
  const uint64_t window = benchmarkBdpWindowBytes();
  benchmarkConnectionWindow = window;
  benchmarkStreamWindow = window;
  benchmarkWindowProfile = "wan-bdp";
}

static void configureBenchmarkProfiles(std::string_view requestedNetwork)
{
  benchmarkBuildProfile = envString("QUICPERF_BUILD_PROFILE", "native-lto");
  benchmarkWindowProfile = envString("QUICPERF_WINDOW_PROFILE", "default");
  benchmarkCongestionProfile = envString("QUICPERF_CONGESTION_PROFILE", "path-auto");
  benchmarkNetworkProfile = envString("QUICPERF_NETWORK_PROFILE", requestedNetwork == "iouring" ? requestedNetwork.data() : "syscall");
  benchmarkPathProfile = envString("QUICPERF_PATH_PROFILE", "loopback");
  benchmarkTlsVerifyMode = envString("QUICPERF_TLS_VERIFY_MODE", envString("QUICPERF_TLS_VERIFY", "disabled"));
  if (!tlsVerifyModeIsKnown(benchmarkTlsVerifyMode))
  {
    fprintf(stderr, "QUICPERF_TLS_VERIFY_MODE must be disabled, peer or chain\n");
    exit(2);
  }
  benchmarkTlsCertProfile = envString("QUICPERF_TLS_CERT_PROFILE", "ed25519");
  benchmarkServerTargetConnections = static_cast<uint32_t>(envU64("QUICPERF_SERVER_CONNECTIONS", 1));
  benchmarkPathRttUs = envU64("QUICPERF_PATH_RTT_US", 0);
  benchmarkPathDownlinkBps = envU64("QUICPERF_PATH_DOWNLINK_BPS", 0);
  benchmarkPathUplinkBps = envU64("QUICPERF_PATH_UPLINK_BPS", 0);
  benchmarkPathMaxRateBps = envU64("QUICPERF_PATH_MAX_RATE_BPS", std::max(benchmarkPathDownlinkBps, benchmarkPathUplinkBps));
  benchmarkPicoquicPacketTrainMode = static_cast<uint32_t>(envFlag("QUICPERF_PICOQUIC_PACKET_TRAIN", false));
  benchmarkPicoquicBdpFrameMode = static_cast<uint32_t>(envFlag("QUICPERF_PICOQUIC_BDP_FRAME", true));
  // The path-derived seed is off unless requested: only picoquic has it, and
  // a default must not favor one library.
  benchmarkPicoquicBdpSeedMode = static_cast<uint32_t>(envFlag("QUICPERF_PICOQUIC_BDP_SEED", false));
  benchmarkPicoquicBdpSeedImmediateMode = static_cast<uint32_t>(envFlag("QUICPERF_PICOQUIC_BDP_SEED_IMMEDIATE", benchmarkPicoquicBdpSeedMode != 0));

  if (strcmp(benchmarkWindowProfile, "large") == 0)
  {
    benchmarkConnectionWindow = benchmarkLargeConnectionWindow;
    benchmarkStreamWindow = benchmarkLargeStreamWindow;
  }
  else if (strcmp(benchmarkWindowProfile, "bdp") == 0 || strcmp(benchmarkWindowProfile, "wan-bdp") == 0)
  {
    applyBenchmarkBdpWindowProfile();
  }
  else if (strcmp(benchmarkWindowProfile, "default") == 0)
  {
    benchmarkConnectionWindow = benchmarkDefaultConnectionWindow;
    benchmarkStreamWindow = benchmarkDefaultStreamWindow;
  }
  else
  {
    fprintf(stderr, "QUICPERF_WINDOW_PROFILE must be default, large, bdp or wan-bdp\n");
    exit(2);
  }

  static constexpr const char *congestionProfiles[] = {
      "path-auto", "auto", "bbr", "cubic", "loopback-cubic", "none", "aggressive",
      "dcubic", "newreno", "reno", "prague", "c4"};
  if (std::none_of(std::begin(congestionProfiles), std::end(congestionProfiles),
                   [](const char *profile) { return strcmp(benchmarkCongestionProfile, profile) == 0; }))
  {
    fprintf(stderr, "QUICPERF_CONGESTION_PROFILE must be path-auto, auto, bbr, cubic, loopback-cubic, none, "
                    "aggressive, dcubic, newreno, reno, prague or c4\n");
    exit(2);
  }
}

static void configureBenchmarkScenarioProfile(void)
{
  benchmarkMeasureMode = benchmarkMeasureModeFromEnv();
  benchmarkTargetDurationMs = envU64("QUICPERF_TARGET_DURATION_MS", 0);
  if (benchmarkMeasureMode == BenchmarkMeasureMode::duration && benchmarkTargetDurationMs == 0)
  {
    fprintf(stderr, "QUICPERF_MEASURE_MODE=duration requires QUICPERF_TARGET_DURATION_MS > 0\n");
    exit(2);
  }
  benchmarkTargetWarmupMs = envU64("QUICPERF_TARGET_WARMUP_MS", 0);
  benchmarkTargetBytes = envU64("QUICPERF_TARGET_BYTES", 0);
  benchmarkTargetOperations = envU64("QUICPERF_TARGET_OPERATIONS", 0);
  benchmarkTargetConnections = envU64("QUICPERF_TARGET_CONNECTIONS", 0);
  // envU64() maps 0 to its fallback, and 0 paths is an error here.
  const char *pathText = getenv("QUICPERF_PATHS");
  const uint64_t pathCount = pathText != nullptr && pathText[0] != '\0' ? envU64("QUICPERF_PATHS", 0) : 1;
  if (pathCount == 0 || pathCount > 8)
  {
    fprintf(stderr, "QUICPERF_PATHS must be in [1, 8]\n");
    exit(2);
  }
  benchmarkPathCount = static_cast<uint32_t>(pathCount);
  if (benchmarkPicoquicBdpSeedMode && benchmarkPathCount > 1)
  {
    // The seed would give path 0 the window of all paths.
    fprintf(stderr, "QUICPERF_PICOQUIC_BDP_SEED needs QUICPERF_PATHS=1\n");
    exit(2);
  }
  // The 30 ms default outlasts the usual 25 ms ACK delay; a shaped path also
  // needs two of its round trips.
  // envU64() maps 0 to its fallback, and 0 is a valid gap here.
  const char *settleText = getenv("QUICPERF_MULTIPATH_SETTLE_MS");
  const uint64_t settleMs = settleText != nullptr && settleText[0] != '\0' ? envU64("QUICPERF_MULTIPATH_SETTLE_MS", 0) : 30;
  if (settleMs > 1000)
  {
    fprintf(stderr, "QUICPERF_MULTIPATH_SETTLE_MS must be in [0, 1000]\n");
    exit(2);
  }
  benchmarkPathSettleUs = std::max<uint64_t>(settleMs * 1000, 2 * benchmarkPathRttUs);
  benchmarkScenarioProfile = "default";
  benchmarkLossDropEveryPackets = 0;
  benchmarkLossWarmupPackets = envU64("QUICPERF_LOSS_WARMUP_PACKETS", 128);
  const uint64_t defaultScenarioOperations = benchmarkScenario == BenchmarkScenario::datagram ? 8'388'608 : 1024;
  benchmarkScenarioOperations = benchmarkTargetOperations > 0
                                    ? benchmarkTargetOperations
                                    : envU64("QUICPERF_SCENARIO_OPERATIONS", defaultScenarioOperations);
  if (benchmarkMeasureMode == BenchmarkMeasureMode::duration &&
      benchmarkTargetOperations == 0 &&
      getenv("QUICPERF_SCENARIO_OPERATIONS") == nullptr &&
      benchmarkScenarioIsSmallGenericStreamWorkload(benchmarkScenario))
  {
    benchmarkScenarioOperations = 1'048'576;
  }
  if (benchmarkMeasureMode == BenchmarkMeasureMode::duration &&
      benchmarkTargetOperations == 0 &&
      getenv("QUICPERF_SCENARIO_OPERATIONS") == nullptr &&
      benchmarkScenario == BenchmarkScenario::datagram)
  {
    benchmarkScenarioOperations = 0;
  }
  const uint64_t defaultStreamsInFlight = benchmarkScenario == BenchmarkScenario::datagram ? 1024 : 8;
  benchmarkScenarioStreamsInFlight = static_cast<uint32_t>(envU64("QUICPERF_STREAMS_IN_FLIGHT", defaultStreamsInFlight));
  benchmarkScenarioRequestBytes = static_cast<uint32_t>(envU64("QUICPERF_REQUEST_BYTES", 64));
  benchmarkScenarioResponseBytes = static_cast<uint32_t>(envU64("QUICPERF_RESPONSE_BYTES", 1024));
  benchmarkScenarioMessageBytes = static_cast<uint32_t>(envU64("QUICPERF_MESSAGE_BYTES", 64));
  benchmarkIdleHoldMs = envU64("QUICPERF_IDLE_HOLD_MS", 1000);

  if (strcmp(benchmarkWindowProfile, "default") == 0 &&
      strcmp(benchmarkPathProfile, "loopback") != 0 &&
      !benchmarkIsFlowControl())
  {
    applyBenchmarkBdpWindowProfile();
  }

  if (benchmarkIsFlowControl())
  {
    benchmarkScenarioProfile = "small_flow_windows";
    if (strcmp(benchmarkWindowProfile, "default") == 0)
    {
      benchmarkConnectionWindow = benchmarkFlowControlConnectionWindow;
      benchmarkStreamWindow = benchmarkFlowControlStreamWindow;
      benchmarkWindowProfile = "flow-control-small";
    }
  }
  else if (benchmarkIsLossRecovery())
  {
    benchmarkScenarioProfile = envString("QUICPERF_LOSS_PROFILE", "deterministic_loss_download");
    benchmarkLossDropEveryPackets = envU64("QUICPERF_LOSS_DROP_EVERY_PACKETS", 5000);
  }
  else if (benchmarkScenarioIsGenericStreamWorkload(benchmarkScenario))
  {
    benchmarkScenarioProfile = benchmarkScenario == BenchmarkScenario::close_reset_cleanup
                                   ? envString("QUICPERF_CLOSE_PROFILE", "graceful_fin_cleanup")
                                   : envString("QUICPERF_SCENARIO_PROFILE", "generic_stream");
    const uint64_t requestedBidiStreams =
        benchmarkMeasureMode == BenchmarkMeasureMode::duration &&
                benchmarkScenarioIsSmallGenericStreamWorkload(benchmarkScenario)
            ? benchmarkDurationMaxBidiStreams
            : benchmarkGenericStreamsPerConnection() + 16ULL;
    benchmarkMaxBidiStreams = std::max<uint64_t>(benchmarkMaxBidiStreams, requestedBidiStreams);
  }
  else if (benchmarkScenario == BenchmarkScenario::datagram)
  {
    benchmarkScenarioProfile = envString("QUICPERF_SCENARIO_PROFILE", "datagram_echo");
  }
  else if (benchmarkIsIdleFootprint())
  {
    benchmarkScenarioProfile = envString("QUICPERF_SCENARIO_PROFILE", "idle_established_no_app_data");
  }

  if (benchmarkMeasureMode == BenchmarkMeasureMode::duration &&
      benchmarkTargetDurationMs > 0 &&
      benchmarkScenarioUsesSharedTransfer(benchmarkScenario) &&
      !benchmarkIsUpload() &&
      !benchmarkIsConnect())
  {
    benchmarkMaxBidiStreams = std::max<uint64_t>(benchmarkMaxBidiStreams, 2);
  }

  if (benchmarkIsResumptionScenario() && getenv("QUICPERF_SERVER_CONNECTIONS") == nullptr)
  {
    benchmarkServerTargetConnections = std::max<uint32_t>(2, benchmarkServerTargetConnections * 2);
  }
}

static void installNoNewThreadGuard(void)
{
#if defined(__linux__) && defined(__x86_64__)
  struct sock_filter filter[] = {
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, arch)),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, nr)),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_clone, 0, 1),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
#ifdef __NR_clone3
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_clone3, 0, 1),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
#endif
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_fork, 0, 1),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_vfork, 0, 1),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
  };
  struct sock_fprog program = {
      .len = static_cast<unsigned short>(sizeof(filter) / sizeof(filter[0])),
      .filter = filter,
  };

  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
      syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &program) != 0)
  {
    fprintf(stderr, "failed to install no-new-thread syscall guard: errno=%d\n", errno);
    abort();
  }
#endif
}

static int currentThreadCount(void)
{
  FILE *status = fopen("/proc/self/status", "r");
  if (status == nullptr)
  {
    return -1;
  }

  char line[256];
  while (fgets(line, sizeof(line), status) != nullptr)
  {
    if (strncmp(line, "Threads:", 8) != 0)
    {
      continue;
    }

    char *value = line + 8;
    while (*value == '\t' || *value == ' ')
    {
      ++value;
    }
    int threads = atoi(value);
    fclose(status);
    return threads;
  }

  fclose(status);
  return -1;
}

struct ThreadStats {
  int countedThreads = 0;
  int totalThreads = 0;
  int kernelIowqThreads = 0;
};

static ThreadStats currentThreadStats(void)
{
  ThreadStats stats = {};
  DIR *tasks = opendir("/proc/self/task");
  if (tasks == nullptr)
  {
    stats.countedThreads = currentThreadCount();
    stats.totalThreads = stats.countedThreads;
    return stats;
  }

  struct dirent *entry;
  while ((entry = readdir(tasks)) != nullptr)
  {
    if (entry->d_name[0] == '.')
    {
      continue;
    }

    ++stats.totalThreads;
    char path[256];
    snprintf(path, sizeof(path), "/proc/self/task/%s/comm", entry->d_name);
    FILE *comm = fopen(path, "r");
    if (comm == nullptr)
    {
      ++stats.countedThreads;
      continue;
    }

    char name[128] = {};
    bool kernelIowq = false;
    if (fgets(name, sizeof(name), comm) != nullptr)
    {
      name[strcspn(name, "\n")] = '\0';
      kernelIowq = strncmp(name, "iou-wrk-", 8) == 0;
    }
    fclose(comm);

    if (kernelIowq)
    {
      ++stats.kernelIowqThreads;
    }
    else
    {
      ++stats.countedThreads;
    }
  }
  closedir(tasks);
  return stats;
}

static void verifyThreadCount(const char *role, const char *phase, int expectedThreads)
{
  ThreadStats stats = {};
  for (int attempt = 0; attempt < 50; ++attempt)
  {
    stats = currentThreadStats();
    if (stats.countedThreads == expectedThreads)
    {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (stats.countedThreads != expectedThreads)
  {
    fprintf(stderr, "thread-count check failed: role=%s phase=%s pid=%ld expected_threads=%d threads=%d total_threads=%d kernel_iowq_threads=%d\n",
            role, phase, static_cast<long>(getpid()), expectedThreads, stats.countedThreads, stats.totalThreads, stats.kernelIowqThreads);
    DIR *tasks = opendir("/proc/self/task");
    if (tasks != nullptr)
    {
      struct dirent *entry;
      while ((entry = readdir(tasks)) != nullptr)
      {
        if (entry->d_name[0] == '.')
        {
          continue;
        }
        char path[256];
        snprintf(path, sizeof(path), "/proc/self/task/%s/comm", entry->d_name);
        FILE *comm = fopen(path, "r");
        if (comm == nullptr)
        {
          continue;
        }
        char name[128] = {};
        if (fgets(name, sizeof(name), comm) != nullptr)
        {
          name[strcspn(name, "\n")] = '\0';
          fprintf(stderr, "thread-count task tid=%s comm=%s\n", entry->d_name, name);
        }
        fclose(comm);
      }
      closedir(tasks);
    }
    abort();
  }

  printf("quicperf_thread_check library=%s role=%s phase=%s pid=%ld expected_threads=%d threads=%d total_threads=%d kernel_iowq_threads=%d status=ok\n",
         benchmarkLibrary(), role, phase, static_cast<long>(getpid()), expectedThreads, stats.countedThreads, stats.totalThreads, stats.kernelIowqThreads);
}

// In duration mode a row reports what the adapter measured inside its window.
// An adapter that measured no window fails the run instead of reporting the
// work-mode units over wall time.
template <typename Client>
static void readDurationReport(const Client *client, uint64_t& units, double& seconds)
{
  if (benchmarkMeasureMode == BenchmarkMeasureMode::duration)
  {
    units = client->completedUnitsForReport();
    seconds = client->measuredSecondsForReport();
    if (seconds <= 0.0)
    {
      fprintf(stderr, "%s: duration mode ended without a measured window\n", benchmarkLibrary());
      abort();
    }
  }
}

// mode (client or server) networking (iouring or syscall) serverIpAddress (any, loopback, or ipv6)
int main(int argc, char *argv[])
{
  setvbuf(stdout, nullptr, _IOLBF, 0);
  setvbuf(stderr, nullptr, _IONBF, 0);

  if (argc < 4)
  {
    usage(argv[0]);
    return 2;
  }

  std::string_view role = argv[1];
  std::string_view network = argv[2];
  configureBenchmarkProfiles(network);

  if ((role != "server" && role != "client") ||
      (network != "syscall" && network != "iouring"))
  {
    usage(argv[0]);
    return 2;
  }

#ifdef TCPPERF
  if (network == "iouring")
  {
    fprintf(stderr, "tcpperf: iouring is unsupported; TCP+TLS is wired to the blocking syscall backend in this harness\n");
    return 77;
  }
#endif

  const uint64_t configuredBytesForTest = envU64("QUICPERF_TEST_BYTES", defaultTestBytes);
  const uint64_t bytesForTest = envU64("QUICPERF_TARGET_BYTES", 0) > 0
                                    ? envU64("QUICPERF_TARGET_BYTES", configuredBytesForTest)
                                    : configuredBytesForTest;
  BenchmarkScenario selectedScenario = BenchmarkScenario::download;
  if (!parseBenchmarkScenario(envString("QUICPERF_SCENARIO", "download"), selectedScenario))
  {
    usage(argv[0]);
    return 2;
  }
  if (argc >= 5 && !parseBenchmarkScenario(argv[4], selectedScenario))
  {
    usage(argv[0]);
    return 2;
  }
  benchmarkScenario = selectedScenario;
  configureBenchmarkScenarioProfile();
  if (!benchmarkScenarioSupportedByAdapter(benchmarkScenario))
  {
    printf("quicperf_run_result library=%s scenario=%s status=unsupported reason=%s\n",
           benchmarkLibrary(), benchmarkScenarioName(benchmarkScenario), benchmarkScenarioUnsupportedReason(benchmarkScenario));
    return 77;
  }
  if (const char *reason = multipathUnsupportedReason(); reason != nullptr)
  {
    printf("quicperf_run_result library=%s scenario=%s status=unsupported reason=%s\n",
           benchmarkLibrary(), benchmarkScenarioName(benchmarkScenario), reason);
    return 77;
  }
  const int extraArgc = argc > 5 ? argc - 5 : 0;
  char **extraArgv = argc > 5 ? argv + 5 : argv + argc;
  const uint16_t serverPort = envPort("QUICPERF_SERVER_PORT", 4433);

  const char *localAddressText = envString("QUICPERF_LOCAL_ADDRESS", argv[3]);
  const char *remoteAddressText = envString("QUICPERF_REMOTE_ADDRESS", argv[3]);
  std::vector<struct in6_addr> remoteAddresses;
  if (!parseBenchmarkAddressList(localAddressText, pathLocalAddresses))
  {
    fprintf(stderr, "invalid local IPv6 address: %s\n", localAddressText);
    return 2;
  }
  if (!parseBenchmarkAddressList(remoteAddressText, remoteAddresses))
  {
    fprintf(stderr, "invalid remote IPv6 address: %s\n", remoteAddressText);
    return 2;
  }
  // The client may have an address per path; the server has one.
  const size_t clientAddressCount = role == "server" ? remoteAddresses.size() : pathLocalAddresses.size();
  const size_t serverAddressCount = role == "server" ? pathLocalAddresses.size() : remoteAddresses.size();
  if (serverAddressCount != 1 || (clientAddressCount != 1 && clientAddressCount != benchmarkPathCount))
  {
    fprintf(stderr, "the client needs 1 or QUICPERF_PATHS addresses and the server 1, not %zu and %zu\n",
            clientAddressCount, serverAddressCount);
    return 2;
  }
  localAddress = pathLocalAddresses[0];
  serverAddress = remoteAddresses[0];
  pathLocalAddresses.resize(benchmarkPathCount, localAddress);

  if (role == "server")
  {
    tls_cert = envString("QUICPERF_TLS_CERT", "tls/bench.cert.pem");
    tls_key = envString("QUICPERF_TLS_KEY", "tls/bench.key.pem");
    tls_chain = envString("QUICPERF_TLS_CHAIN", "tls/bench.chain.pem");

    installNoNewThreadGuard();
    verifyThreadCount(argv[1], "entry", 1);

    benchmarkResetDatagramClientCounters();
    benchmarkResetUdpCounters();

    auto runServerTest = [&]<Mode mode>(QuicLibrary<mode> *server) -> void {
      server->instanceSetup(serverPort, extraArgc, extraArgv);
      if (benchmarkIsResumedConnect() && !server->supportsSessionResumption())
      {
        printf("quicperf_run_result library=%s scenario=%s status=unsupported reason=%s\n",
               benchmarkLibrary(), benchmarkScenarioName(benchmarkScenario), benchmarkScenarioUnsupportedReason(benchmarkScenario));
        delete server;
        std::exit(77);
      }
      if (benchmarkIsZeroRttReqResp() && !server->supportsZeroRtt())
      {
        printf("quicperf_run_result library=%s scenario=%s status=unsupported reason=%s\n",
               benchmarkLibrary(), benchmarkScenarioName(benchmarkScenario), benchmarkScenarioUnsupportedReason(benchmarkScenario));
        delete server;
        std::exit(77);
      }
      if (benchmarkMeasureMode == BenchmarkMeasureMode::duration &&
          !server->supportsDurationMode(benchmarkScenario))
      {
        printf("quicperf_run_result library=%s scenario=%s status=unsupported reason=requires_duration_mode_adapter_api\n",
               benchmarkLibrary(), benchmarkScenarioName(benchmarkScenario));
        delete server;
        std::exit(77);
      }
      printf("quicperf_server_ready library=%s scenario=%s role=server network=%s address=%s local_address=%s remote_address=%s path_profile=%s port=%u\n",
             benchmarkLibrary(), benchmarkScenarioName(benchmarkScenario),
             benchmarkNetworkLabel(network), argv[3], localAddressText, remoteAddressText, benchmarkPathProfile, static_cast<unsigned>(serverPort));
      server->startPerfTest();
      delete server;
      verifyThreadCount(argv[1], "complete", 1);

      if (benchmarkScenario == BenchmarkScenario::datagram)
      {
        const uint64_t udpPacketsSent = benchmarkUdpPacketsSentTotal.load(std::memory_order_relaxed);
        const uint64_t udpPacketsReceived = benchmarkUdpPacketsReceivedTotal.load(std::memory_order_relaxed);
        const uint64_t udpSendSyscalls = benchmarkUdpSendSyscallsTotal.load(std::memory_order_relaxed);
        const uint64_t udpRecvPolls = benchmarkUdpRecvPollsTotal.load(std::memory_order_relaxed);
        printf("quicperf_result library=%s scenario=%s role=server network=%s address=%s local_address=%s remote_address=%s "
               "build_profile=%s window_profile=%s congestion_profile=%s network_profile=%s path_profile=%s "
               "app_chunk=%u server_connections=%u tls_verify_mode=%s tls_cert_profile=%s "
               "adapter_features=%s initial_cwnd_packets=%u ack_frequency_packets=%u "
               "socket_sndbuf_requested=%" PRIu64 " socket_sndbuf_effective=%d "
               "socket_rcvbuf_requested=%" PRIu64 " socket_rcvbuf_effective=%d "
               "scenario_profile=%s loss_drop_every_packets=%" PRIu64 " loss_warmup_packets=%" PRIu64 " paths=%u "
               "udp_packets_sent=%" PRIu64 " udp_packets_received=%" PRIu64 " "
               "udp_send_syscalls=%" PRIu64 " udp_recv_polls=%" PRIu64 " status=complete\n",
               benchmarkLibrary(), benchmarkScenarioName(benchmarkScenario), benchmarkNetworkLabel(network), argv[3], localAddressText, remoteAddressText,
               benchmarkBuildProfile, benchmarkWindowProfile, benchmarkCongestionProfile, benchmarkNetworkProfile, benchmarkPathProfile,
               benchmarkAppChunkSize, benchmarkServerTargetConnections, benchmarkTlsVerifyMode, benchmarkTlsCertProfile,
               benchmarkAdapterFeatures(), benchmarkAdapterInitialCwndPackets(), benchmarkAdapterAckFrequencyPackets(),
               benchmarkConnectionWindow, benchmarkSocketSndbufEffective.load(std::memory_order_relaxed),
               benchmarkConnectionWindow, benchmarkSocketRcvbufEffective.load(std::memory_order_relaxed),
               benchmarkScenarioProfile, benchmarkLossDropEveryPackets, benchmarkLossWarmupPackets, benchmarkPathCount,
               udpPacketsSent, udpPacketsReceived, udpSendSyscalls, udpRecvPolls);
        return;
      }

      printf("quicperf_result library=%s scenario=%s role=server network=%s address=%s local_address=%s remote_address=%s "
             "build_profile=%s window_profile=%s congestion_profile=%s network_profile=%s path_profile=%s "
             "app_chunk=%u server_connections=%u tls_verify_mode=%s tls_cert_profile=%s "
             "adapter_features=%s initial_cwnd_packets=%u ack_frequency_packets=%u "
             "socket_sndbuf_requested=%" PRIu64 " socket_sndbuf_effective=%d "
             "socket_rcvbuf_requested=%" PRIu64 " socket_rcvbuf_effective=%d "
             "scenario_profile=%s loss_drop_every_packets=%" PRIu64 " loss_warmup_packets=%" PRIu64 " paths=%u "
             "status=complete\n",
             benchmarkLibrary(), benchmarkScenarioName(benchmarkScenario), benchmarkNetworkLabel(network), argv[3], localAddressText, remoteAddressText,
             benchmarkBuildProfile, benchmarkWindowProfile, benchmarkCongestionProfile, benchmarkNetworkProfile, benchmarkPathProfile,
             benchmarkAppChunkSize, benchmarkServerTargetConnections, benchmarkTlsVerifyMode, benchmarkTlsCertProfile,
             benchmarkAdapterFeatures(), benchmarkAdapterInitialCwndPackets(), benchmarkAdapterAckFrequencyPackets(),
             benchmarkConnectionWindow, benchmarkSocketSndbufEffective.load(std::memory_order_relaxed),
             benchmarkConnectionWindow, benchmarkSocketRcvbufEffective.load(std::memory_order_relaxed),
             benchmarkScenarioProfile, benchmarkLossDropEveryPackets, benchmarkLossWarmupPackets, benchmarkPathCount);
    };

    if (network == "iouring")
    {
      runServerTest(libraryForChoice<Mode::server | Mode::iouring>());
    }
    else
    {
      runServerTest(libraryForChoice<Mode::server | Mode::syscall>());
    }
  }
  else
  {
    tls_cert = envString("QUICPERF_TLS_CERT", "tls/bench.cert.pem");
    tls_key = envString("QUICPERF_TLS_KEY", "tls/bench.key.pem");
    tls_chain = envString("QUICPERF_TLS_CHAIN", "tls/bench.chain.pem");

    const uint16_t nThreads = static_cast<uint16_t>(envU64("QUICPERF_CLIENT_THREADS", 1));
    const uint16_t clientBasePort = envPortAllowZero("QUICPERF_CLIENT_BASE_PORT", 0);
    if (nThreads == 0)
    {
      fprintf(stderr, "QUICPERF_CLIENT_THREADS must be at least 1\n");
      return 2;
    }
    // Each thread sums its own handshake times; the sums of threads that run
    // at the same time do not add up to a rate.
    if (nThreads > 1 && (benchmarkIsConnect() || benchmarkIsResumedConnect()))
    {
      printf("quicperf_run_result library=%s scenario=%s status=unsupported reason=requires_one_client_thread\n",
             benchmarkLibrary(), benchmarkScenarioName(benchmarkScenario));
      return 77;
    }

    struct sockaddr_in6 *server_in6 = (struct sockaddr_in6 *)calloc(1, sizeof(struct sockaddr_in6));
    server_in6->sin6_family = AF_INET6;
    server_in6->sin6_flowinfo = 0;
    server_in6->sin6_port = htons(serverPort);
    server_in6->sin6_addr = serverAddress;

    std::vector<std::jthread> threads;
    std::vector<double> seconds(nThreads, 0.0);
    std::vector<double> minimumPathShares(nThreads, 0.0);
    std::vector<uint64_t> windowStartsUs(nThreads, 0);
    std::vector<uint64_t> completedUnits(nThreads, 0);
    std::vector<std::string> resumptionProofLabels(nThreads);
    std::atomic<uint16_t> guardWaiters = 0;
    std::atomic<bool> guardInstalled = false;
    std::atomic<uint16_t> clientsReady = 0;
    std::atomic<bool> harnessReadyVerified = false;
    std::atomic<uint64_t> harnessStartAtUs = 0;
    std::atomic<uint16_t> clientsSettled = 0;
    std::atomic<uint64_t> windowStartAtUs = 0;

    auto releaseClientHarness = [&](uint16_t threadIndex, const std::function<void(void)>& pump = nullptr) {
      auto wait = [&] {
        if (pump)
        {
          pump();
        }
        else
        {
          std::this_thread::yield();
        }
      };
      clientsReady.fetch_add(1, std::memory_order_acq_rel);
      while (clientsReady.load(std::memory_order_acquire) != nThreads)
      {
        wait();
      }
      if (threadIndex == 0)
      {
        verifyThreadCount(argv[1], "harness_ready", nThreads);
        const uint64_t startAt = nThreads > 1 ? steadyNowUs() + 10'000 : steadyNowUs();
        harnessStartAtUs.store(startAt, std::memory_order_release);
        harnessReadyVerified.store(true, std::memory_order_release);
      }
      else
      {
        while (!harnessReadyVerified.load(std::memory_order_acquire))
        {
          wait();
        }
      }
      const uint64_t startAt = harnessStartAtUs.load(std::memory_order_acquire);
      while (steadyNowUs() < startAt)
      {
        wait();
      }
    };

    // Multipath: the threads settle their paths for different times, so they
    // meet again to start their measured windows together. The last one sets
    // the start; a pump may block for 1 ms, so the final wait does not pump.
    auto alignWindowStarts = [&](const std::function<void(void)>& pump) {
      if (clientsSettled.fetch_add(1, std::memory_order_acq_rel) + 1 == nThreads)
      {
        windowStartAtUs.store(steadyNowUs() + 3'000, std::memory_order_release);
      }
      uint64_t startAt = 0;
      while ((startAt = windowStartAtUs.load(std::memory_order_acquire)) == 0 || steadyNowUs() + 1'500 < startAt)
      {
        pump();
      }
      while (steadyNowUs() < startAt)
      {
        std::this_thread::yield();
      }
    };

    auto clientPortForOffset = [&](const char *label, uint16_t threadIndex, uint64_t connectionIndex, uint64_t offset) -> uint16_t {
      if (clientBasePort == 0)
      {
        return 0;
      }
      const uint64_t port = static_cast<uint64_t>(clientBasePort) + offset;
      if (port > 65'535)
      {
        fprintf(stderr, "%s client port exceeds 65535: base=%u threads=%u thread=%u connection=%" PRIu64 "\n",
                label, clientBasePort, nThreads, threadIndex, connectionIndex);
        abort();
      }
      return static_cast<uint16_t>(port);
    };

    std::vector<std::vector<std::function<void()>>> deferredClientDeletes(nThreads);
    auto deferClientDelete = [&](uint16_t threadIndex, auto *deferredClient) {
      if (deferredClient != nullptr)
      {
        deferredClientDeletes[threadIndex].emplace_back([deferredClient] {
          delete deferredClient;
        });
      }
    };

    auto runClientTest = [&]<Mode mode>(QuicLibrary<mode> *client, uint16_t threadIndex) -> void {
      client->instanceSetup(clientPortForOffset("client", threadIndex, 0, threadIndex), extraArgc, extraArgv);
      if (benchmarkIsResumedConnect() && !client->supportsSessionResumption())
      {
        printf("quicperf_run_result library=%s scenario=%s status=unsupported reason=%s\n",
               benchmarkLibrary(), benchmarkScenarioName(benchmarkScenario), benchmarkScenarioUnsupportedReason(benchmarkScenario));
        delete client;
        std::exit(77);
      }
      if (benchmarkIsZeroRttReqResp() && !client->supportsZeroRtt())
      {
        printf("quicperf_run_result library=%s scenario=%s status=unsupported reason=%s\n",
               benchmarkLibrary(), benchmarkScenarioName(benchmarkScenario), benchmarkScenarioUnsupportedReason(benchmarkScenario));
        delete client;
        std::exit(77);
      }
      if (benchmarkMeasureMode == BenchmarkMeasureMode::duration &&
          !client->supportsDurationMode(benchmarkScenario))
      {
        printf("quicperf_run_result library=%s scenario=%s status=unsupported reason=requires_duration_mode_adapter_api\n",
               benchmarkLibrary(), benchmarkScenarioName(benchmarkScenario));
        delete client;
        std::exit(77);
      }


      if (benchmarkIsResumptionScenario())
      {
        if (benchmarkIsResumedConnect())
        {
          const uint64_t targetConnections = std::max<uint64_t>(1, benchmarkTargetConnections);
          std::vector<BenchmarkResumptionState> states;
          states.reserve(static_cast<size_t>(targetConnections));

          for (uint64_t connectionIndex = 0; connectionIndex < targetConnections; ++connectionIndex)
          {
            QuicLibrary<mode> *warmupClient = client;
            if (connectionIndex > 0)
            {
              warmupClient = libraryForChoice<mode>();
              const uint64_t warmupOffset =
                  static_cast<uint64_t>(threadIndex) +
                  connectionIndex * 2ULL * static_cast<uint64_t>(nThreads);
              warmupClient->instanceSetup(clientPortForOffset("resumption warmup", threadIndex, connectionIndex, warmupOffset), extraArgc, extraArgv);
            }

            BenchmarkResumptionState state;
            {
              BenchmarkForceWorkModeScope forceWorkMode;
              warmupClient->connectToServer((struct sockaddr *)server_in6);
              warmupClient->openStream();
              warmupClient->startPerfTest(benchmarkConnectCleanupBytes);
              warmupClient->postPerfTest();
            }
            if (!warmupClient->exportResumptionState(state))
            {
              fprintf(stderr, "%s: failed to export resumption state after warmup\n", benchmarkLibrary());
              abort();
            }
            states.push_back(std::move(state));
            deferClientDelete(threadIndex, warmupClient);
          }
          client = nullptr;

          releaseClientHarness(threadIndex);

          // The window is the resumed handshake plus stream creation. Client
          // setup and the cleanup exchange stay outside it.
          uint64_t resumedConfirmed = 0;
          std::chrono::steady_clock::duration measured{};
          for (uint64_t connectionIndex = 0; connectionIndex < targetConnections; ++connectionIndex)
          {
            QuicLibrary<mode> *measuredClient = libraryForChoice<mode>();
            const uint64_t measuredOffset =
                static_cast<uint64_t>(threadIndex) +
                static_cast<uint64_t>(nThreads) +
                connectionIndex * 2ULL * static_cast<uint64_t>(nThreads);
            measuredClient->instanceSetup(clientPortForOffset("resumption measured", threadIndex, connectionIndex, measuredOffset), extraArgc, extraArgv);
            if (!measuredClient->importResumptionState(states[static_cast<size_t>(connectionIndex)], false))
            {
              fprintf(stderr, "%s: failed to import resumption state before measured connection\n", benchmarkLibrary());
              abort();
            }
            const auto start = std::chrono::steady_clock::now();
            measuredClient->connectToServer((struct sockaddr *)server_in6);
            measuredClient->openStream();
            measured += std::chrono::steady_clock::now() - start;
            const bool resumed = measuredClient->connectionWasResumed();
            if (!resumed)
            {
              fprintf(stderr, "%s: measured connection did not prove resumption\n", benchmarkLibrary());
              abort();
            }
            ++resumedConfirmed;
            if (resumptionProofLabels[threadIndex].empty())
            {
              resumptionProofLabels[threadIndex] = measuredClient->resumptionProofLabel();
            }
            measuredClient->startPerfTest(benchmarkConnectCleanupBytes);
            measuredClient->postPerfTest();
            benchmarkRecordResumptionResult(resumed, false, false, false);
            deferClientDelete(threadIndex, measuredClient);
          }
          const double time = std::chrono::duration<double>(measured).count();
          const double connectionsPerSecond = static_cast<double>(targetConnections) / time;
          const char *proofLabel = resumptionProofLabels[threadIndex].empty()
                                       ? "adapter_api"
                                       : resumptionProofLabels[threadIndex].c_str();
          printf("quicperf_thread library=%s scenario=%s role=client network=%s address=%s local_address=%s remote_address=%s path_profile=%s thread=%u connections=%" PRIu64 " seconds=%.9f resumption_attempted=%" PRIu64 " resumption_confirmed=%" PRIu64 " zero_rtt_attempted=0 zero_rtt_accepted=0 zero_rtt_rejected=0 resumption_proof=%s connections_per_second=%.6f\n",
                 benchmarkLibrary(), benchmarkScenarioName(benchmarkScenario), benchmarkNetworkLabel(network), argv[3], localAddressText, remoteAddressText, benchmarkPathProfile, threadIndex,
                 targetConnections, time, targetConnections, resumedConfirmed, proofLabel, connectionsPerSecond);
          seconds[threadIndex] = time;
          return;
        }

        BenchmarkResumptionState state;
        {
          BenchmarkForceWorkModeScope forceWorkMode;
          client->connectToServer((struct sockaddr *)server_in6);
          client->startPerfTest(benchmarkConnectCleanupBytes);
          client->postPerfTest();
        }
        if (!client->exportResumptionState(state))
        {
          fprintf(stderr, "%s: failed to export resumption state after warmup\n", benchmarkLibrary());
          abort();
        }
        deferClientDelete(threadIndex, client);

        client = libraryForChoice<mode>();
        client->instanceSetup(clientPortForOffset("resumption measured", threadIndex, 0, static_cast<uint64_t>(nThreads) + threadIndex), extraArgc, extraArgv);
        if (!client->importResumptionState(state, true))
        {
          fprintf(stderr, "%s: failed to import resumption state before measured connection\n", benchmarkLibrary());
          abort();
        }

        releaseClientHarness(threadIndex);

        auto start = std::chrono::steady_clock::now();
        client->connectToServerForZeroRtt((struct sockaddr *)server_in6);
        client->startPerfTest(bytesForTest);
        auto end = std::chrono::steady_clock::now();
        double time = std::chrono::duration<double>(end - start).count();

        const bool resumed = client->connectionWasResumed();
        const bool zeroAttempted = client->zeroRttWasAttempted();
        const bool zeroAccepted = client->zeroRttWasAccepted();
        const bool zeroRejected = client->zeroRttWasRejected();
        resumptionProofLabels[threadIndex] = client->resumptionProofLabel();
        if (!resumed)
        {
          fprintf(stderr, "%s: measured connection did not prove resumption\n", benchmarkLibrary());
          abort();
        }
        if (!zeroAttempted)
        {
          fprintf(stderr, "%s: measured connection did not attempt 0-RTT\n", benchmarkLibrary());
          abort();
        }

        client->postPerfTest();
        uint64_t unitsForTest = benchmarkScenarioUnitsPerThread(bytesForTest);
        readDurationReport(client, unitsForTest, time);
        const double requestsPerSecond = ((double)unitsForTest) / time;
        printf("quicperf_thread library=%s scenario=%s role=client network=%s address=%s local_address=%s remote_address=%s path_profile=%s thread=%u units=%" PRIu64 " seconds=%.9f resumption_attempted=1 resumption_confirmed=%u zero_rtt_attempted=%u zero_rtt_accepted=%u zero_rtt_rejected=%u resumption_proof=%s requests_per_second=%.6f\n",
               benchmarkLibrary(), benchmarkScenarioName(benchmarkScenario), benchmarkNetworkLabel(network), argv[3], localAddressText, remoteAddressText, benchmarkPathProfile, threadIndex,
               unitsForTest, time, resumed ? 1 : 0, zeroAttempted ? 1 : 0, zeroAccepted ? 1 : 0, zeroRejected ? 1 : 0,
               resumptionProofLabels[threadIndex].c_str(), requestsPerSecond);
        benchmarkRecordResumptionResult(resumed, zeroAttempted, zeroAccepted, zeroRejected);
        deferClientDelete(threadIndex, client);
        client = nullptr;
        completedUnits[threadIndex] = unitsForTest;
        seconds[threadIndex] = time;
        return;
      }

      if (benchmarkIsConnect())
      {
        const uint64_t targetConnections = std::max<uint64_t>(1, benchmarkTargetConnections);
        releaseClientHarness(threadIndex);

        // The window is the handshake plus stream creation. Client setup and
        // the cleanup exchange stay outside it.
        std::chrono::steady_clock::duration measured{};

        for (uint64_t connectionIndex = 0; connectionIndex < targetConnections; ++connectionIndex)
        {
          QuicLibrary<mode> *activeClient = client;
          if (connectionIndex > 0)
          {
            activeClient = libraryForChoice<mode>();
            const uint64_t localOffset =
                static_cast<uint64_t>(threadIndex) +
                connectionIndex * static_cast<uint64_t>(nThreads);
            activeClient->instanceSetup(clientPortForOffset("connect", threadIndex, connectionIndex, localOffset), extraArgc, extraArgv);
          }

          const auto start = std::chrono::steady_clock::now();
          activeClient->connectToServer((struct sockaddr *)server_in6);
          activeClient->openStream();
          measured += std::chrono::steady_clock::now() - start;
          activeClient->startPerfTest(benchmarkConnectCleanupBytes);
          activeClient->postPerfTest();
          deferClientDelete(threadIndex, activeClient);
        }
        client = nullptr;

        double time = std::chrono::duration<double>(measured).count();
        const double connectionsPerSecond = static_cast<double>(targetConnections) / time;

        printf("quicperf_thread library=%s scenario=%s role=client network=%s address=%s local_address=%s remote_address=%s path_profile=%s thread=%u connections=%" PRIu64 " seconds=%.9f connections_per_second=%.6f\n",
               benchmarkLibrary(), benchmarkScenarioName(benchmarkScenario), benchmarkNetworkLabel(network), argv[3], localAddressText, remoteAddressText, benchmarkPathProfile, threadIndex, targetConnections, time, connectionsPerSecond);

        seconds[threadIndex] = time;
        return;
      }

      if (benchmarkIsIdleFootprint())
      {
        client->connectToServer((struct sockaddr *)server_in6);
        client->openStream();
        releaseClientHarness(threadIndex);

        auto start = std::chrono::steady_clock::now();
        client->idleHold(benchmarkIdleHoldMs);
        auto end = std::chrono::steady_clock::now();
        double time = std::chrono::duration<double>(end - start).count();

        client->startPerfTest(benchmarkConnectCleanupBytes);
        client->postPerfTest();
        delete client;

        printf("quicperf_thread library=%s scenario=%s role=client network=%s address=%s local_address=%s remote_address=%s path_profile=%s thread=%u units=1 seconds=%.9f idle_hold_seconds=%.9f idle_connections=1\n",
               benchmarkLibrary(), benchmarkScenarioName(benchmarkScenario), benchmarkNetworkLabel(network), argv[3], localAddressText, remoteAddressText, benchmarkPathProfile, threadIndex, time, time);

        seconds[threadIndex] = time;
        return;
      }

      client->connectToServer((struct sockaddr *)server_in6);
      const bool harnessOpensStream = !benchmarkScenarioOpensOwnStreams(benchmarkScenario);
      if (benchmarkPathCount > 1)
      {
        // A multipath client keeps its connection running while it waits for
        // the other threads, then settles its paths right before its window.
        // The stream opens last: running the connection after it opens could
        // start the transfer.
        releaseClientHarness(threadIndex, [&] { client->pumpBriefly(); });
        if (!client->settlePaths())
        {
          fprintf(stderr, "%s: the paths are still busy 2 s after they opened\n", benchmarkLibrary());
          abort();
        }
        if (nThreads > 1)
        {
          alignWindowStarts([&] { client->pumpBriefly(); });
        }
        if (harnessOpensStream)
        {
          client->openStream();
        }
      }
      else
      {
        if (harnessOpensStream)
        {
          client->openStream();
        }
        releaseClientHarness(threadIndex);
      }

      // The multipath gate counts the measured window only, not the
      // handshake or the validation of the extra paths.
      std::vector<NetworkPathCounters> windowCounters;
      if (benchmarkPathCount > 1)
      {
        if (!client->multipathWasNegotiated())
        {
          fprintf(stderr, "%s: multipath was not negotiated\n", benchmarkLibrary());
          abort();
        }
        if (client->pathCount() != benchmarkPathCount)
        {
          fprintf(stderr, "%s: %u client paths, expected %u\n", benchmarkLibrary(), client->pathCount(), benchmarkPathCount);
          abort();
        }
        for (uint16_t path = 0; path < client->pathCount(); ++path)
        {
          const NetworkPathCounters counters = client->countersForPath(path);
          if (counters.bytesSent == 0 || counters.bytesReceived == 0)
          {
            fprintf(stderr, "%s: path %u did not exchange packets before the measured window\n", benchmarkLibrary(), path);
            abort();
          }
          windowCounters.push_back(counters);
        }
      }
      client->windowEndCounters.clear();
      auto start = std::chrono::steady_clock::now();
      windowStartsUs[threadIndex] = std::chrono::duration_cast<std::chrono::microseconds>(start.time_since_epoch()).count();
      client->startPerfTest(bytesForTest);
      auto end = std::chrono::steady_clock::now();
      const bool durationWindow = benchmarkDurationModeActive();
      if (durationWindow && client->windowEndCounters.size() != windowCounters.size())
      {
        fprintf(stderr, "%s: the duration run did not record the end of its multipath window\n", benchmarkLibrary());
        abort();
      }
      for (uint16_t path = 0; path < windowCounters.size(); ++path)
      {
        const NetworkPathCounters atEnd = durationWindow ? client->windowEndCounters[path] : client->countersForPath(path);
        windowCounters[path] = {atEnd.packetsSent - windowCounters[path].packetsSent, atEnd.bytesSent - windowCounters[path].bytesSent,
                                atEnd.packetsReceived - windowCounters[path].packetsReceived,
                                atEnd.bytesReceived - windowCounters[path].bytesReceived};
      }
      client->postPerfTest();
      double time = std::chrono::duration<double>(end - start).count();
      uint64_t unitsForTest = benchmarkScenarioUnitsPerThread(bytesForTest);
      readDurationReport(client, unitsForTest, time);
      const bool reportsThroughput = strcmp(benchmarkScenarioMetricName(benchmarkScenario), "throughput_gbps") == 0;
      const double metricValue = reportsThroughput
                                     ? ((double)unitsForTest * 8.0) / time / 1'000'000'000.0
                                     : ((double)unitsForTest) / time;
      if (benchmarkPathCount > 1)
      {
        // A multipath row needs data during the measured window, counted by
        // the UDP sockets, not the library. A path that carried no data or
        // less than the minimum share flags the row instead of stopping it,
        // so that the library's scheduling stays visible; negotiation and
        // every path were checked before the window.
        uint64_t totalBytes = 0;
        for (const NetworkPathCounters& counters : windowCounters)
        {
          totalBytes += counters.bytesSent + counters.bytesReceived;
        }
        if (totalBytes == 0)
        {
          fprintf(stderr, "%s: no path carried data in the measured window\n", benchmarkLibrary());
          abort();
        }
        std::string pathFields;
        double minimumShare = 1.0;
        for (uint16_t path = 0; path < windowCounters.size(); ++path)
        {
          const NetworkPathCounters& counters = windowCounters[path];
          const uint64_t pathBytes = counters.bytesSent + counters.bytesReceived;
          minimumShare = std::min(minimumShare, static_cast<double>(pathBytes) / static_cast<double>(totalBytes));
          char fields[256];
          snprintf(fields, sizeof(fields),
                   " path%u_packets_sent=%" PRIu64 " path%u_bytes_sent=%" PRIu64 " path%u_packets_received=%" PRIu64 " path%u_bytes_received=%" PRIu64,
                   path, counters.packetsSent, path, counters.bytesSent, path, counters.packetsReceived, path, counters.bytesReceived);
          pathFields += fields;
        }
        minimumPathShares[threadIndex] = minimumShare;
        printf("quicperf_multipath library=%s scenario=%s role=client thread=%u paths=%u path_settle_us=%" PRIu64
               " negotiated=1 multipath_status=%s minimum_path_share=%.6f%s\n",
               benchmarkLibrary(), benchmarkScenarioName(benchmarkScenario), threadIndex, benchmarkPathCount, benchmarkPathSettleUs,
               multipathStatus(minimumShare), minimumShare, pathFields.c_str());
      }
      delete client;

      printf("quicperf_thread library=%s scenario=%s role=client network=%s address=%s local_address=%s remote_address=%s path_profile=%s thread=%u units=%" PRIu64 " seconds=%.9f %s=%.6f\n",
             benchmarkLibrary(), benchmarkScenarioName(benchmarkScenario), benchmarkNetworkLabel(network), argv[3], localAddressText, remoteAddressText, benchmarkPathProfile, threadIndex,
             unitsForTest, time, benchmarkScenarioMetricName(benchmarkScenario), metricValue);
      completedUnits[threadIndex] = unitsForTest;
      seconds[threadIndex] = time;
    };

    auto waitForGuard = [&] {
      guardWaiters.fetch_add(1, std::memory_order_acq_rel);
      while (!guardInstalled.load(std::memory_order_acquire))
      {
        std::this_thread::yield();
      }
    };

    for (uint16_t threadIndex = 1; threadIndex < nThreads; ++threadIndex)
    {
      threads.emplace_back([&, threadIndex](std::stop_token st) {
        waitForGuard();
        if (network == "iouring")
        {
          runClientTest(libraryForChoice<Mode::client | Mode::iouring>(), threadIndex);
        }
        else
        {
          runClientTest(libraryForChoice<Mode::client | Mode::syscall>(), threadIndex);
        }
      });
    }

    while (guardWaiters.load(std::memory_order_acquire) != static_cast<uint16_t>(nThreads - 1))
    {
      std::this_thread::yield();
    }
    installNoNewThreadGuard();
    benchmarkResetDatagramClientCounters();
    benchmarkResetUdpCounters();
    benchmarkResetResumptionCounters();
    verifyThreadCount(argv[1], "guard_installed", nThreads);
    guardInstalled.store(true, std::memory_order_release);

    if (network == "iouring")
    {
      runClientTest(libraryForChoice<Mode::client | Mode::iouring>(), 0);
    }
    else
    {
      runClientTest(libraryForChoice<Mode::client | Mode::syscall>(), 0);
    }

    for (auto& thread : threads)
    {
      thread.join();
    }
    for (auto& threadDeletes : deferredClientDeletes)
    {
      for (auto& deleteClient : threadDeletes)
      {
        deleteClient();
      }
    }
    deferredClientDeletes.clear();

    double maxSeconds = 0;
    double minimumPathShare = 1.0;
    for (uint16_t threadIndex = 0; threadIndex < nThreads; ++threadIndex)
    {
      maxSeconds = std::max(maxSeconds, seconds[threadIndex]);
      minimumPathShare = std::min(minimumPathShare, minimumPathShares[threadIndex]);
    }
    const auto [earliestStart, latestStart] = std::minmax_element(windowStartsUs.begin(), windowStartsUs.end());
    const std::string clientPathFields = clientResultPathFields(minimumPathShare, *latestStart - *earliestStart);
    verifyThreadCount(argv[1], "complete", 1);

    if (benchmarkIsConnect())
    {
      const uint64_t targetConnections = std::max<uint64_t>(1, benchmarkTargetConnections);
      const uint64_t totalConnections = static_cast<uint64_t>(nThreads) * targetConnections;
      const double connectionsPerSecond = static_cast<double>(totalConnections) / maxSeconds;
      printf("quicperf_result library=%s scenario=%s role=client network=%s address=%s local_address=%s remote_address=%s threads=%u "
             "build_profile=%s window_profile=%s congestion_profile=%s network_profile=%s path_profile=%s "
             "app_chunk=%u server_connections=%u tls_verify_mode=%s tls_cert_profile=%s "
             "adapter_features=%s initial_cwnd_packets=%u ack_frequency_packets=%u "
             "socket_sndbuf_requested=%" PRIu64 " socket_sndbuf_effective=%d "
             "socket_rcvbuf_requested=%" PRIu64 " socket_rcvbuf_effective=%d "
             "scenario_profile=%s loss_drop_every_packets=%" PRIu64 " loss_warmup_packets=%" PRIu64 " %s"
             "connections=%u wall_seconds=%.9f connections_per_second=%.6f\n",
             benchmarkLibrary(), benchmarkScenarioName(benchmarkScenario), benchmarkNetworkLabel(network), argv[3], localAddressText, remoteAddressText, nThreads,
             benchmarkBuildProfile, benchmarkWindowProfile, benchmarkCongestionProfile, benchmarkNetworkProfile, benchmarkPathProfile,
             benchmarkAppChunkSize, benchmarkServerTargetConnections, benchmarkTlsVerifyMode, benchmarkTlsCertProfile,
             benchmarkAdapterFeatures(), benchmarkAdapterInitialCwndPackets(), benchmarkAdapterAckFrequencyPackets(),
             benchmarkConnectionWindow, benchmarkSocketSndbufEffective.load(std::memory_order_relaxed),
             benchmarkConnectionWindow, benchmarkSocketRcvbufEffective.load(std::memory_order_relaxed),
             benchmarkScenarioProfile, benchmarkLossDropEveryPackets, benchmarkLossWarmupPackets, clientPathFields.c_str(),
             static_cast<uint32_t>(totalConnections), maxSeconds, connectionsPerSecond);
      return 0;
    }

    if (benchmarkIsIdleFootprint())
    {
      const uint64_t idleConnections = nThreads;
      printf("quicperf_result library=%s scenario=%s role=client network=%s address=%s local_address=%s remote_address=%s threads=%u "
             "build_profile=%s window_profile=%s congestion_profile=%s network_profile=%s path_profile=%s "
             "app_chunk=%u server_connections=%u tls_verify_mode=%s tls_cert_profile=%s "
             "adapter_features=%s initial_cwnd_packets=%u ack_frequency_packets=%u "
             "socket_sndbuf_requested=%" PRIu64 " socket_sndbuf_effective=%d "
             "socket_rcvbuf_requested=%" PRIu64 " socket_rcvbuf_effective=%d "
             "scenario_profile=%s loss_drop_every_packets=%" PRIu64 " loss_warmup_packets=%" PRIu64 " %s"
             "units_per_thread=1 total_units=%" PRIu64 " wall_seconds=%.9f idle_hold_seconds=%.9f idle_connections=%" PRIu64 "\n",
             benchmarkLibrary(), benchmarkScenarioName(benchmarkScenario), benchmarkNetworkLabel(network), argv[3], localAddressText, remoteAddressText, nThreads,
             benchmarkBuildProfile, benchmarkWindowProfile, benchmarkCongestionProfile, benchmarkNetworkProfile, benchmarkPathProfile,
             benchmarkAppChunkSize, benchmarkServerTargetConnections, benchmarkTlsVerifyMode, benchmarkTlsCertProfile,
             benchmarkAdapterFeatures(), benchmarkAdapterInitialCwndPackets(), benchmarkAdapterAckFrequencyPackets(),
             benchmarkConnectionWindow, benchmarkSocketSndbufEffective.load(std::memory_order_relaxed),
             benchmarkConnectionWindow, benchmarkSocketRcvbufEffective.load(std::memory_order_relaxed),
             benchmarkScenarioProfile, benchmarkLossDropEveryPackets, benchmarkLossWarmupPackets, clientPathFields.c_str(),
             idleConnections, maxSeconds, maxSeconds, idleConnections);
      return 0;
    }

    const uint64_t fallbackUnitsPerThread = benchmarkScenarioUnitsPerThread(bytesForTest);
    uint64_t totalUnits = fallbackUnitsPerThread * nThreads;
    uint64_t unitsPerThread = fallbackUnitsPerThread;
    if (benchmarkMeasureMode == BenchmarkMeasureMode::duration)
    {
      totalUnits = 0;
      for (uint16_t threadIndex = 0; threadIndex < nThreads; ++threadIndex)
      {
        totalUnits += completedUnits[threadIndex];
      }
      unitsPerThread = nThreads == 0 ? 0 : totalUnits / nThreads;
    }
    const bool reportsThroughput = strcmp(benchmarkScenarioMetricName(benchmarkScenario), "throughput_gbps") == 0;
    const double metricValue = reportsThroughput
                                   ? ((double)totalUnits * 8.0) / maxSeconds / 1'000'000'000.0
                                   : ((double)totalUnits) / maxSeconds;

    if (benchmarkIsResumptionScenario())
    {
      const uint64_t resumptionAttempted = benchmarkResumptionAttemptedTotal.load(std::memory_order_relaxed);
      const uint64_t resumptionConfirmed = benchmarkResumptionConfirmedTotal.load(std::memory_order_relaxed);
      const uint64_t zeroRttAttempted = benchmarkZeroRttAttemptedTotal.load(std::memory_order_relaxed);
      const uint64_t zeroRttAccepted = benchmarkZeroRttAcceptedTotal.load(std::memory_order_relaxed);
      const uint64_t zeroRttRejected = benchmarkZeroRttRejectedTotal.load(std::memory_order_relaxed);
      const char *proofLabel = resumptionProofLabels.empty() || resumptionProofLabels[0].empty()
                                   ? "adapter_api"
                                   : resumptionProofLabels[0].c_str();
      printf("quicperf_result library=%s scenario=%s role=client network=%s address=%s local_address=%s remote_address=%s threads=%u "
             "build_profile=%s window_profile=%s congestion_profile=%s network_profile=%s path_profile=%s "
             "app_chunk=%u server_connections=%u tls_verify_mode=%s tls_cert_profile=%s "
             "adapter_features=%s initial_cwnd_packets=%u ack_frequency_packets=%u "
             "socket_sndbuf_requested=%" PRIu64 " socket_sndbuf_effective=%d "
             "socket_rcvbuf_requested=%" PRIu64 " socket_rcvbuf_effective=%d "
             "scenario_profile=%s loss_drop_every_packets=%" PRIu64 " loss_warmup_packets=%" PRIu64 " %s"
             "resumption_attempted=%" PRIu64 " resumption_confirmed=%" PRIu64 " "
             "zero_rtt_attempted=%" PRIu64 " zero_rtt_accepted=%" PRIu64 " zero_rtt_rejected=%" PRIu64 " "
             "resumption_proof=%s units_per_thread=%" PRIu64 " total_units=%" PRIu64 " wall_seconds=%.9f %s=%.6f\n",
             benchmarkLibrary(), benchmarkScenarioName(benchmarkScenario), benchmarkNetworkLabel(network), argv[3], localAddressText, remoteAddressText, nThreads,
             benchmarkBuildProfile, benchmarkWindowProfile, benchmarkCongestionProfile, benchmarkNetworkProfile, benchmarkPathProfile,
             benchmarkAppChunkSize, benchmarkServerTargetConnections, benchmarkTlsVerifyMode, benchmarkTlsCertProfile,
             benchmarkAdapterFeatures(), benchmarkAdapterInitialCwndPackets(), benchmarkAdapterAckFrequencyPackets(),
             benchmarkConnectionWindow, benchmarkSocketSndbufEffective.load(std::memory_order_relaxed),
             benchmarkConnectionWindow, benchmarkSocketRcvbufEffective.load(std::memory_order_relaxed),
             benchmarkScenarioProfile, benchmarkLossDropEveryPackets, benchmarkLossWarmupPackets, clientPathFields.c_str(),
             resumptionAttempted, resumptionConfirmed, zeroRttAttempted, zeroRttAccepted, zeroRttRejected,
             proofLabel, unitsPerThread, totalUnits, maxSeconds, benchmarkScenarioMetricName(benchmarkScenario), metricValue);
      return 0;
    }

    if (benchmarkScenario == BenchmarkScenario::datagram)
    {
      const uint64_t datagramSent = benchmarkDatagramClientSentTotal.load(std::memory_order_relaxed);
      const uint64_t datagramReceived = benchmarkDatagramClientReceivedTotal.load(std::memory_order_relaxed);
      const uint64_t datagramLost = datagramSent > datagramReceived ? datagramSent - datagramReceived : 0;
      const double datagramDeliveryRatio = datagramSent == 0 ? 0.0 : (double)datagramReceived / (double)datagramSent;
      const uint64_t udpPacketsSent = benchmarkUdpPacketsSentTotal.load(std::memory_order_relaxed);
      const uint64_t udpPacketsReceived = benchmarkUdpPacketsReceivedTotal.load(std::memory_order_relaxed);
      const uint64_t udpSendSyscalls = benchmarkUdpSendSyscallsTotal.load(std::memory_order_relaxed);
      const uint64_t udpRecvPolls = benchmarkUdpRecvPollsTotal.load(std::memory_order_relaxed);
      const double datagramsPerUdpPacket = udpPacketsReceived == 0 ? 0.0 : (double)datagramReceived / (double)udpPacketsReceived;
      const double datagramMetricValue = maxSeconds <= 0.0 ? 0.0 : (double)datagramReceived / maxSeconds;
      printf("quicperf_result library=%s scenario=%s role=client network=%s address=%s local_address=%s remote_address=%s threads=%u "
             "build_profile=%s window_profile=%s congestion_profile=%s network_profile=%s path_profile=%s "
             "app_chunk=%u server_connections=%u tls_verify_mode=%s tls_cert_profile=%s "
             "adapter_features=%s initial_cwnd_packets=%u ack_frequency_packets=%u "
             "socket_sndbuf_requested=%" PRIu64 " socket_sndbuf_effective=%d "
             "socket_rcvbuf_requested=%" PRIu64 " socket_rcvbuf_effective=%d "
             "scenario_profile=%s loss_drop_every_packets=%" PRIu64 " loss_warmup_packets=%" PRIu64 " %s"
             "units_per_thread=%" PRIu64 " total_units=%" PRIu64 " wall_seconds=%.9f "
             "datagram_sent=%" PRIu64 " datagram_received=%" PRIu64 " datagram_lost=%" PRIu64 " "
             "datagram_delivery_ratio=%.9f udp_packets_sent=%" PRIu64 " udp_packets_received=%" PRIu64 " "
             "udp_send_syscalls=%" PRIu64 " udp_recv_polls=%" PRIu64 " datagrams_per_udp_packet=%.9f %s=%.6f\n",
             benchmarkLibrary(), benchmarkScenarioName(benchmarkScenario), benchmarkNetworkLabel(network), argv[3], localAddressText, remoteAddressText, nThreads,
             benchmarkBuildProfile, benchmarkWindowProfile, benchmarkCongestionProfile, benchmarkNetworkProfile, benchmarkPathProfile,
             benchmarkAppChunkSize, benchmarkServerTargetConnections, benchmarkTlsVerifyMode, benchmarkTlsCertProfile,
             benchmarkAdapterFeatures(), benchmarkAdapterInitialCwndPackets(), benchmarkAdapterAckFrequencyPackets(),
             benchmarkConnectionWindow, benchmarkSocketSndbufEffective.load(std::memory_order_relaxed),
             benchmarkConnectionWindow, benchmarkSocketRcvbufEffective.load(std::memory_order_relaxed),
             benchmarkScenarioProfile, benchmarkLossDropEveryPackets, benchmarkLossWarmupPackets, clientPathFields.c_str(),
             unitsPerThread, totalUnits, maxSeconds, datagramSent, datagramReceived, datagramLost,
             datagramDeliveryRatio, udpPacketsSent, udpPacketsReceived, udpSendSyscalls, udpRecvPolls,
             datagramsPerUdpPacket, benchmarkScenarioMetricName(benchmarkScenario), datagramMetricValue);
      return 0;
    }

    printf("quicperf_result library=%s scenario=%s role=client network=%s address=%s local_address=%s remote_address=%s threads=%u "
           "build_profile=%s window_profile=%s congestion_profile=%s network_profile=%s path_profile=%s "
           "app_chunk=%u server_connections=%u tls_verify_mode=%s tls_cert_profile=%s "
           "adapter_features=%s initial_cwnd_packets=%u ack_frequency_packets=%u "
           "socket_sndbuf_requested=%" PRIu64 " socket_sndbuf_effective=%d "
           "socket_rcvbuf_requested=%" PRIu64 " socket_rcvbuf_effective=%d "
           "scenario_profile=%s loss_drop_every_packets=%" PRIu64 " loss_warmup_packets=%" PRIu64 " %s"
           "units_per_thread=%" PRIu64 " total_units=%" PRIu64 " wall_seconds=%.9f %s=%.6f\n",
           benchmarkLibrary(), benchmarkScenarioName(benchmarkScenario), benchmarkNetworkLabel(network), argv[3], localAddressText, remoteAddressText, nThreads,
           benchmarkBuildProfile, benchmarkWindowProfile, benchmarkCongestionProfile, benchmarkNetworkProfile, benchmarkPathProfile,
           benchmarkAppChunkSize, benchmarkServerTargetConnections, benchmarkTlsVerifyMode, benchmarkTlsCertProfile,
           benchmarkAdapterFeatures(), benchmarkAdapterInitialCwndPackets(), benchmarkAdapterAckFrequencyPackets(),
           benchmarkConnectionWindow, benchmarkSocketSndbufEffective.load(std::memory_order_relaxed),
           benchmarkConnectionWindow, benchmarkSocketRcvbufEffective.load(std::memory_order_relaxed),
           benchmarkScenarioProfile, benchmarkLossDropEveryPackets, benchmarkLossWarmupPackets, clientPathFields.c_str(),
           unitsPerThread, totalUnits, maxSeconds, benchmarkScenarioMetricName(benchmarkScenario), metricValue);
  }
}
