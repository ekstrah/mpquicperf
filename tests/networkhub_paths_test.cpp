// NetworkHub with two paths: each packet leaves through the socket of its path,
// and each received packet reports the path whose socket received it. Runs on
// both the syscall and the io_uring backend over IPv6 loopback.

#include <arpa/inet.h>
#include <csignal>
#include <netinet/in.h>
#include <sys/prctl.h>
#include <sys/wait.h>

static struct in6_addr localAddress = IN6ADDR_LOOPBACK_INIT;

#include "../perf.services.h"
#include "../perf.networking.h"

static uint16_t portOf(UDPSocket& socket)
{
  return ntohs(socket.address<struct sockaddr_in6>()->sin6_port);
}

template <Mode mode>
static void sendOne(NetworkHub<mode>& hub, uint16_t path, const struct sockaddr *destination, uint8_t value)
{
  MultiUDPContext *batch = hub.sendPool.get();
  UDPContext *packet = batch->nextPacket();
  struct iovec payload = {&value, 1};
  packet->copyInAddress(destination);
  packet->copyInIov(payload);
  packet->path = path;
  hub.sendBatch(batch);
  hub.flush();
}

struct Received {
  uint16_t path;
  struct sockaddr_in6 source;
  uint8_t value;
};

template <Mode mode>
static std::vector<Received> receive(NetworkHub<mode>& hub, size_t expected)
{
  std::vector<Received> received;
  const uint64_t deadlineUs = timeNowUs() + 2'000'000;
  while (received.size() < expected && timeNowUs() < deadlineUs)
  {
    hub.recvmsgWithTimeout(100'000, [&](UDPContext *msg) {
      received.push_back({msg->path, *msg->address<struct sockaddr_in6>(), msg->buffer()[0]});
    });
  }
  return received;
}

template <Mode clientMode, Mode serverMode>
static int testTwoPaths(const char *label)
{
  int ret = 0;
  NetworkHub<serverMode> server(0);
  NetworkHub<clientMode> client(std::vector<NetworkPathEndpoint>{{localAddress, 0}, {localAddress, 0}});
  const uint16_t clientPorts[2] = {portOf(client.socket(0)), portOf(client.socket(1))};

  if (client.pathCount() != 2 || clientPorts[0] == clientPorts[1])
  {
    fprintf(stderr, "%s: expected two client sockets on distinct ports\n", label);
    ret = -1;
  }

  // Client to server: the source port tells which client socket sent it.
  if (ret == 0)
  {
    for (uint16_t path = 0; path < 2; ++path)
    {
      sendOne(client, path, server.socket().address(), static_cast<uint8_t>(path));
    }
    std::vector<Received> atServer = receive(server, 2);
    if (atServer.size() != 2)
    {
      fprintf(stderr, "%s: server received %zu packets, expected 2\n", label, atServer.size());
      ret = -1;
    }
    for (size_t i = 0; ret == 0 && i < atServer.size(); ++i)
    {
      const Received& packet = atServer[i];
      if (packet.path != 0 || packet.value > 1 || ntohs(packet.source.sin6_port) != clientPorts[packet.value])
      {
        fprintf(stderr, "%s: server got value %u on path %u from port %u, expected port %u\n", label,
                packet.value, packet.path, ntohs(packet.source.sin6_port), clientPorts[packet.value % 2]);
        ret = -1;
      }
    }

    // Server to client: a reply to port P must arrive on the client path bound to P.
    for (size_t i = 0; ret == 0 && i < atServer.size(); ++i)
    {
      sendOne(server, 0, reinterpret_cast<const struct sockaddr *>(&atServer[i].source), atServer[i].value);
    }
    std::vector<Received> atClient = ret == 0 ? receive(client, 2) : std::vector<Received>{};
    if (ret == 0 && atClient.size() != 2)
    {
      fprintf(stderr, "%s: client received %zu packets, expected 2\n", label, atClient.size());
      ret = -1;
    }
    for (size_t i = 0; ret == 0 && i < atClient.size(); ++i)
    {
      if (atClient[i].path != atClient[i].value)
      {
        fprintf(stderr, "%s: reply for path %u arrived on path %u\n", label, atClient[i].value, atClient[i].path);
        ret = -1;
      }
    }
  }

  // Each socket counted what it carried: one 1-byte packet each way per client
  // path, and both of each on the single server path.
  for (uint16_t path = 0; ret == 0 && path < 2; ++path)
  {
    const NetworkPathCounters& counters = client.countersForPath(path);
    if (counters.packetsSent != 1 || counters.bytesSent != 1 ||
        counters.packetsReceived != 1 || counters.bytesReceived != 1)
    {
      fprintf(stderr, "%s: client path %u counted %" PRIu64 " packets/%" PRIu64 " bytes sent, %" PRIu64 " packets/%" PRIu64
                      " bytes received, expected 1 of each\n",
              label, path, counters.packetsSent, counters.bytesSent, counters.packetsReceived, counters.bytesReceived);
      ret = -1;
    }
  }
  if (ret == 0)
  {
    const NetworkPathCounters& counters = server.countersForPath(0);
    if (counters.packetsSent != 2 || counters.bytesSent != 2 ||
        counters.packetsReceived != 2 || counters.bytesReceived != 2)
    {
      fprintf(stderr, "%s: server counted %" PRIu64 " packets/%" PRIu64 " bytes sent, %" PRIu64 " packets/%" PRIu64
                      " bytes received, expected 2 of each\n",
              label, counters.packetsSent, counters.bytesSent, counters.packetsReceived, counters.bytesReceived);
      ret = -1;
    }
  }

  fprintf(stderr, "%s: %s\n", label, ret == 0 ? "ok" : "FAILED");
  return ret;
}

// A send batch of several packets leaves in one sendmmsg call on the syscall
// backend, and every packet arrives.
static int testSyscallBatchedSend(void)
{
  int ret = 0;
  constexpr uint16_t batchPackets = 8;
  const BenchmarkScenario savedScenario = benchmarkScenario;
  benchmarkScenario = BenchmarkScenario::datagram; // UDP counters only count in this scenario
  NetworkHub<Mode::server | Mode::syscall> server(0);
  NetworkHub<Mode::client | Mode::syscall> client(0);

  MultiUDPContext *batch = client.sendPool.get();
  for (uint16_t i = 0; i < batchPackets; ++i)
  {
    uint8_t payload[batchPackets] = {static_cast<uint8_t>(i)};
    struct iovec iov = {payload, static_cast<size_t>(i) + 1}; // distinct sizes: no GSO coalescing
    UDPContext *packet = batch->nextPacket();
    packet->copyInAddress(server.socket().address());
    packet->copyInIov(iov);
  }
  const uint64_t syscallsBefore = benchmarkUdpSendSyscallsTotal.load();
  client.sendBatch(batch);
  const uint64_t syscalls = benchmarkUdpSendSyscallsTotal.load() - syscallsBefore;
  const size_t received = receive(server, batchPackets).size();

  if (syscalls != 1 || received != batchPackets)
  {
    fprintf(stderr, "syscall batched send: %" PRIu64 " sendmmsg calls for %u packets (expected 1), %zu received\n",
            syscalls, batchPackets, received);
    ret = -1;
  }
  benchmarkScenario = savedScenario;
  fprintf(stderr, "syscall batched send: %s\n", ret == 0 ? "ok" : "FAILED");
  return ret;
}

// io_uring: a send queued by sendBatch and submitted by a receive wait (not by
// flush) still counts as one send syscall.
static int testIouringSubmitCountsSends(void)
{
  int ret = 0;
  const BenchmarkScenario savedScenario = benchmarkScenario;
  benchmarkScenario = BenchmarkScenario::datagram; // UDP counters only count in this scenario
  NetworkHub<Mode::server | Mode::iouring> server(0);
  NetworkHub<Mode::client | Mode::iouring> client(0);

  MultiUDPContext *batch = client.sendPool.get();
  UDPContext *packet = batch->nextPacket();
  uint8_t byte = 7;
  struct iovec payload = {&byte, 1};
  packet->copyInAddress(server.socket().address());
  packet->copyInIov(payload);
  const uint64_t syscallsBefore = benchmarkUdpSendSyscallsTotal.load();
  client.sendBatch(batch); // queued, not submitted
  client.recvmsgWithTimeout(10'000, [](UDPContext *) {}); // submits the queued send
  const uint64_t syscalls = benchmarkUdpSendSyscallsTotal.load() - syscallsBefore;
  const size_t received = receive(server, 1).size();

  if (syscalls != 1 || received != 1)
  {
    fprintf(stderr, "iouring submit accounting: %" PRIu64 " send syscalls counted (expected 1), %zu received\n",
            syscalls, received);
    ret = -1;
  }
  benchmarkScenario = savedScenario;
  fprintf(stderr, "iouring submit accounting: %s\n", ret == 0 ? "ok" : "FAILED");
  return ret;
}

// A send the kernel rejects stops the run (abort) on both backends.
template <Mode mode>
static int testSendErrorAborts(const char *label)
{
  int ret = 0;
  pid_t child = fork();
  if (child == 0)
  {
    prctl(PR_SET_DUMPABLE, 0); // the abort is expected: no core dump
    NetworkHub<mode> hub(0);
    MultiUDPContext *batch = hub.sendPool.get();
    UDPContext *packet = batch->nextPacket();
    uint8_t byte = 0;
    struct iovec payload = {&byte, 1};
    struct sockaddr_in6 unspecified = {}; // AF_UNSPEC: an IPv6 socket rejects it
    packet->copyInAddress(reinterpret_cast<struct sockaddr *>(&unspecified));
    packet->copyInIov(payload);
    hub.sendBatch(batch);
    for (int i = 0; i < 100; ++i) // io_uring reports the error on completion
    {
      hub.drainSendCompletions();
      usleep(1000);
    }
    _exit(0); // reached only if the error was ignored
  }
  int status = 0;
  waitpid(child, &status, 0);
  if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT)
  {
    fprintf(stderr, "%s send error: run continued (exit status %d)\n", label, status);
    ret = -1;
  }
  fprintf(stderr, "%s send error aborts: %s\n", label, ret == 0 ? "ok" : "FAILED");
  return ret;
}

// A library's local address names its path, on path 0 too; an unset address
// is path 0, and an address of no client socket, or an IPv4 address with a
// client socket's port, stops the run.
static int testPathForLocalAddress(void)
{
  int ret = 0;
  NetworkHub<Mode::client | Mode::syscall> client(std::vector<NetworkPathEndpoint>{{localAddress, 0}, {localAddress, 0}});
  struct sockaddr_in6 unset = {};
  for (uint16_t path = 0; path < 2; ++path)
  {
    if (client.pathForLocalAddress(client.socket(path).address()) != path)
    {
      fprintf(stderr, "path %u: its socket address names another path\n", path);
      ret = -1;
    }
  }
  if (client.pathForLocalAddress(reinterpret_cast<struct sockaddr *>(&unset)) != 0)
  {
    fprintf(stderr, "an unset local address is not path 0\n");
    ret = -1;
  }
  auto stopsTheRun = [&](const char *label, const struct sockaddr *address) {
    pid_t child = fork();
    if (child == 0)
    {
      prctl(PR_SET_DUMPABLE, 0); // the abort is expected: no core dump
      client.pathForLocalAddress(address);
      _exit(0); // reached only if the address was accepted
    }
    int status = 0;
    waitpid(child, &status, 0);
    if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT)
    {
      fprintf(stderr, "%s: run continued (exit status %d)\n", label, status);
      ret = -1;
    }
  };
  struct sockaddr_in6 other = *client.socket(1).address<struct sockaddr_in6>();
  other.sin6_port = htons(static_cast<uint16_t>(ntohs(other.sin6_port) ^ 1));
  stopsTheRun("an address of no client socket", reinterpret_cast<struct sockaddr *>(&other));
  struct sockaddr_in ipv4 = {};
  ipv4.sin_family = AF_INET;
  ipv4.sin_port = client.socket(1).address<struct sockaddr_in6>()->sin6_port;
  ipv4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  stopsTheRun("an IPv4 address", reinterpret_cast<struct sockaddr *>(&ipv4));
  fprintf(stderr, "path for local address: %s\n", ret == 0 ? "ok" : "FAILED");
  return ret;
}

int main(void)
{
  int ret = testSendErrorAborts<Mode::client | Mode::syscall>("syscall");
  if (testSendErrorAborts<Mode::client | Mode::iouring>("iouring") != 0)
  {
    ret = -1;
  }
  if (testPathForLocalAddress() != 0)
  {
    ret = -1;
  }
  if (testSyscallBatchedSend() != 0)
  {
    ret = -1;
  }
  if (testIouringSubmitCountsSends() != 0)
  {
    ret = -1;
  }
  if (testTwoPaths<Mode::client | Mode::syscall, Mode::server | Mode::syscall>("syscall") != 0)
  {
    ret = -1;
  }
  if (testTwoPaths<Mode::client | Mode::iouring, Mode::server | Mode::iouring>("iouring") != 0)
  {
    ret = -1;
  }
  return ret == 0 ? 0 : 1;
}
