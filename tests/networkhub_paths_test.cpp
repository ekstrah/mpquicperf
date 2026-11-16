// NetworkHub with two paths: each packet leaves through the socket of its path,
// and each received packet reports the path whose socket received it. Runs on
// both the syscall and the io_uring backend over IPv6 loopback.

#include <arpa/inet.h>
#include <netinet/in.h>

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

  fprintf(stderr, "%s: %s\n", label, ret == 0 ? "ok" : "FAILED");
  return ret;
}

int main(void)
{
  int ret = testTwoPaths<Mode::client | Mode::syscall, Mode::server | Mode::syscall>("syscall");
  if (testTwoPaths<Mode::client | Mode::iouring, Mode::server | Mode::iouring>("iouring") != 0)
  {
    ret = -1;
  }
  return ret == 0 ? 0 : 1;
}
