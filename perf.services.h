#pragma once

#include <netinet/in.h>
#include <sys/socket.h>
#include <chrono>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include <byteswap.h>

#include "perf.benchmark.h"

enum class Mode : uint16_t {

  client = 0b0000'0000'0000'0001,
  server = 0b0000'0000'0000'0010,
  iouring = 0b0000'0000'0000'0100,
  syscall = 0b0000'0000'0000'1000
};

constexpr bool operator&(Mode lhs, Mode rhs)
{
  return static_cast<bool>((static_cast<uint16_t>(lhs) & static_cast<uint16_t>(rhs)) == static_cast<uint16_t>(rhs));
}

constexpr Mode operator|(Mode lhs, Mode rhs)
{
  return static_cast<Mode>(static_cast<uint16_t>(lhs) | static_cast<uint16_t>(rhs));
}

// static const char * modeToString(Mode mode)
// {
// 	if (mode & Mode::server) 	return "server";
// 	else 								return "client";
// }

template <Mode mode>
class NetworkHub;

// UDP datagrams and UDP payload bytes that one path socket sent and received.
// Sent packets are counted after loss injection, when they are handed to the kernel.
struct NetworkPathCounters {
  uint64_t packetsSent = 0;
  uint64_t bytesSent = 0;
  uint64_t packetsReceived = 0;
  uint64_t bytesReceived = 0;
};

struct BenchmarkResumptionState {
  std::vector<uint8_t> session;
  std::vector<uint8_t> transportParams;
  std::string proofLabel;
  std::shared_ptr<void> opaqueState;
};

template <Mode mode>
class QuicLibrary {
public:

  NetworkHub<mode> *networkHub;

  virtual ~QuicLibrary() = default;

  virtual void instanceSetup(uint16_t localPort, int argc, char *argv[]) = 0;

  virtual void connectToServer(struct sockaddr *address) = 0;
  virtual void openStream(void) = 0;
  virtual void startPerfTest(uint64_t nBytes = 0) = 0;
  virtual bool supportsDurationMode(BenchmarkScenario) const
  {
    return false;
  }
  // Duration mode only: units completed and seconds measured inside the window.
  virtual uint64_t completedUnitsForReport(void) const
  {
    return 0;
  }
  virtual double measuredSecondsForReport(void) const
  {
    return 0.0;
  }
  virtual void idleHold(uint64_t holdMs)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(holdMs));
  }
  virtual void postPerfTest() {}
  // Multipath: with benchmarkPathCount > 1, connectToServer() of an adapter
  // that supports it returns after the extra paths are open.
  virtual bool supportsMultipath(void) const
  {
    return false;
  }
  virtual bool multipathWasNegotiated(void) const
  {
    return false;
  }
  // What the UDP socket of each path carried, counted by the shared I/O layer.
  virtual uint16_t pathCount(void) const
  {
    return 1;
  }
  virtual NetworkPathCounters countersForPath(uint16_t) const
  {
    return {};
  }
  // Multipath: run the connection with settlePump() until no packet has
  // crossed a client socket for benchmarkPathSettleUs, just before the
  // measured window. Returns false if the sockets are still busy after 2 s
  // more. While settling, the pump waits at most 1 ms, so the idle gap before
  // the window is the setting, not a library timer.
  virtual void settlePump(void) {}
  bool settlingPaths = false;
  int64_t settleWait(int64_t waitUs) const
  {
    return settlingPaths ? std::min<int64_t>(waitUs, 1000) : waitUs;
  }
  void pumpBriefly(void)
  {
    settlingPaths = true;
    settlePump();
    settlingPaths = false;
  }
  bool settlePaths(void)
  {
    auto packets = [&]() -> uint64_t {
      uint64_t total = 0;
      for (uint16_t path = 0; path < pathCount(); ++path)
      {
        const NetworkPathCounters counters = countersForPath(path);
        total += counters.packetsSent + counters.packetsReceived;
      }
      return total;
    };
    const auto quiet = std::chrono::microseconds(benchmarkPathSettleUs);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2) + quiet;
    auto quietSince = std::chrono::steady_clock::now();
    uint64_t seen = packets();
    bool settled = false;
    while (!settled && std::chrono::steady_clock::now() < deadline)
    {
      pumpBriefly();
      const uint64_t now = packets();
      if (now != seen)
      {
        seen = now;
        quietSince = std::chrono::steady_clock::now();
      }
      settled = std::chrono::steady_clock::now() - quietSince >= quiet;
    }
    return settled;
  }
  // Duration mode: the end of the measured window, before the adapter drains
  // the connection. Records the per-path counters at that point.
  std::vector<NetworkPathCounters> windowEndCounters;
  uint64_t endMeasuredWindow(uint64_t nowUs, uint64_t deadlineUs)
  {
    if (benchmarkPathCount > 1)
    {
      windowEndCounters.clear();
      for (uint16_t path = 0; path < pathCount(); ++path)
      {
        windowEndCounters.push_back(countersForPath(path));
      }
    }
    return std::min(nowUs, deadlineUs);
  }
  virtual bool supportsSessionResumption(void) const
  {
    return false;
  }
  virtual bool supportsZeroRtt(void) const
  {
    return false;
  }
  virtual bool exportResumptionState(BenchmarkResumptionState&)
  {
    return false;
  }
  virtual bool importResumptionState(const BenchmarkResumptionState&, bool)
  {
    return false;
  }
  virtual void connectToServerForZeroRtt(struct sockaddr *address)
  {
    connectToServer(address);
  }
  virtual bool connectionWasResumed(void) const
  {
    return false;
  }
  virtual bool zeroRttWasAttempted(void) const
  {
    return false;
  }
  virtual bool zeroRttWasAccepted(void) const
  {
    return false;
  }
  virtual bool zeroRttWasRejected(void) const
  {
    return false;
  }
  virtual const char *resumptionProofLabel(void) const
  {
    return "none";
  }
};

#ifdef PICOPERF
#include "perf.networking.h"
#include "perf.picoquic.h"
#endif

#ifdef TCPPERF
#include "perf.tls.h"
#include "perf.tcp.h"
#endif

#ifdef TQUICPERF
#include "perf.networking.h"
#include "perf.tquic.h"
#endif

#ifdef XQUICPERF
#include "perf.networking.h"
#include "perf.xquic.h"
#endif

#ifdef NOQPERF
#include "perf.networking.h"
#include "perf.packet_engine.h"
#endif

template <Mode mode>
static QuicLibrary<mode> *libraryForChoice(void)
{
#ifdef PICOPERF
  return new Picoquic<mode>();
#endif
#ifdef TCPPERF
  return new TCPTLS<mode>();
#endif
#ifdef TQUICPERF
  return new Tquic<mode>();
#endif
#ifdef XQUICPERF
  return new Xquic<mode>();
#endif
#ifdef NOQPERF
  return new Noq<mode>();
#endif
}
