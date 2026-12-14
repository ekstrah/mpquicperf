#include "liburing.h"
#include <openssl/rand.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <ctime>
#include <deque>
#include <fcntl.h>
#include <memory>
#include <netinet/udp.h>
#include <poll.h>
#include <cstdio>
#include <cstring>
#include <unistd.h>
#include <vector>
#include <stdlib.h>
#include <cstdlib>

#pragma once

#define likely(x) __builtin_expect((x), 1)
#define unlikely(x) __builtin_expect((x), 0)

uint64_t timeNowUs(void)
{
  return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct MultiUDPContext;

template <typename T>
class Pool {
private:

  uint32_t capacity;
  uint32_t watermark;

  T *base;
  std::vector<T *> available;

public:

  Pool(uint32_t count)
  {
    capacity = count;
    watermark = 0;
    base = new T[count];
    available.reserve(count);
  }

  Pool(const Pool&) = delete;
  Pool& operator=(const Pool&) = delete;

  ~Pool()
  {
    delete[] base;
  }

  uint32_t howManyLeft(void)
  {
    return (capacity - watermark) + available.size();
  }

  T *get(void)
  {
    T *item = NULL;

    if (watermark == capacity)
    {
      if (available.size())
      {
        item = available.back();
        available.pop_back();
      }
    }
    else
    {
      item = &base[watermark++];
    }

    return item;
  }

  void relinquish(T *item)
  {
    available.emplace_back(item);
  }
};

class UDPSocket {
public:

  struct sockaddr_in6 *address6;
  socklen_t addressLen;
  int fd;

  template <typename T = struct sockaddr>
  T *address(void)
  {
    return (T *)address6;
  }

  UDPSocket(const struct in6_addr& localIp, uint16_t port)
  {
    fd = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0)
    {
      fprintf(stderr, "quicperf_socket_error action=socket errno=%d message=%s\n", errno, strerror(errno));
      abort();
    }

    const uint32_t socketBufferBytes = static_cast<uint32_t>(benchmarkConnectionWindow);
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &socketBufferBytes, sizeof(socketBufferBytes));
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &socketBufferBytes, sizeof(socketBufferBytes));
#ifdef UDP_GRO
    if (benchmarkUdpGroEnabled())
    {
      int enabled = 1;
      setsockopt(fd, IPPROTO_UDP, UDP_GRO, &enabled, sizeof(enabled));
    }
#endif
    benchmarkRecordSocketBuffers(fd);

    addressLen = sizeof(struct sockaddr_in6);

    address6 = (struct sockaddr_in6 *)calloc(1, addressLen);
    address6->sin6_family = AF_INET6;
    address6->sin6_flowinfo = 0;
    address6->sin6_port = htons(port);
    address6->sin6_addr = localIp;

    if (bind(fd, (struct sockaddr *)address6, addressLen) != 0)
    {
      fprintf(stderr, "quicperf_socket_error action=bind port=%u errno=%d message=%s\n",
              static_cast<unsigned>(port), errno, strerror(errno));
      abort();
    }
    if (getsockname(fd, (struct sockaddr *)address6, &addressLen) != 0)
    {
      fprintf(stderr, "quicperf_socket_error action=getsockname port=%u errno=%d message=%s\n",
              static_cast<unsigned>(port), errno, strerror(errno));
      abort();
    }
  }

  UDPSocket(const UDPSocket&) = delete;
  UDPSocket& operator=(const UDPSocket&) = delete;

  ~UDPSocket()
  {
    free(address6);
  }
};

constexpr static size_t MAX_IPV6_UDP_PACKET_SIZE = benchmarkUdpPayloadSize;
constexpr static uint16_t MAX_IPV6_UDP_GSO_SEGMENTS = 64;
constexpr static size_t MAX_IPV6_UDP_GSO_PAYLOAD_SIZE = 65'507;
constexpr static size_t MAX_IPV6_UDP_GSO_BUFFER_SIZE = benchmarkUdpPayloadSize * MAX_IPV6_UDP_GSO_SEGMENTS;
constexpr static size_t MAX_IPV6_UDP_GSO_SEND_BUFFER_SIZE = std::min(MAX_IPV6_UDP_GSO_BUFFER_SIZE, MAX_IPV6_UDP_GSO_PAYLOAD_SIZE);

struct UDPContext {

  struct msghdr msg_hdr;
  unsigned int msg_len;
  size_t iov_capacity;
  void *iov_storage;
  uint16_t udp_segment_size;
  uint16_t path;
  alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(uint16_t))];

  UDPContext()
  {
    memset(&msg_hdr, 0, sizeof(struct msghdr));
    msg_hdr.msg_namelen = sizeof(struct sockaddr_storage);
    msg_hdr.msg_name = malloc(msg_hdr.msg_namelen);

    msg_hdr.msg_iov = (struct iovec *)malloc(sizeof(struct iovec));
    msg_hdr.msg_iov[0].iov_len = MAX_IPV6_UDP_PACKET_SIZE;
    iov_storage = malloc(MAX_IPV6_UDP_PACKET_SIZE);
    msg_hdr.msg_iov[0].iov_base = iov_storage;
    msg_hdr.msg_iovlen = 1;
    iov_capacity = MAX_IPV6_UDP_PACKET_SIZE;
    udp_segment_size = 0;
    path = 0;

    // add the interface to every message

    // else if (cmsg->cmsg_level == IPPROTO_IPV6) {
    // if (cmsg->cmsg_type == IPV6_PKTINFO) {
    //     if (addr_dest != NULL) {
    //         struct in6_pktinfo* pPktInfo6 = (struct in6_pktinfo*)CMSG_DATA(cmsg);

    // ((struct sockaddr_in6*)addr_dest)->sin6_family = AF_INET6;
    // ((struct sockaddr_in6*)addr_dest)->sin6_port = 0;
    // memcpy(&((struct sockaddr_in6*)addr_dest)->sin6_addr, &pPktInfo6->ipi6_addr, sizeof(struct in6_addr));

    // if (dest_if != NULL) {
    //     *dest_if = (int)pPktInfo6->ipi6_ifindex;
    // }
    // }
    // }
  }

  UDPContext(const UDPContext&) = delete;
  UDPContext& operator=(const UDPContext&) = delete;

  ~UDPContext()
  {
    free(iov_storage);
    free(msg_hdr.msg_iov);
    free(msg_hdr.msg_name);
  }

  template <typename T = struct sockaddr>
  T *address(void)
  {
    return (T *)msg_hdr.msg_name;
  }

  template <typename T = struct sockaddr>
  const T *address(void) const
  {
    return (const T *)msg_hdr.msg_name;
  }

  uint8_t *buffer(void)
  {
    return (uint8_t *)msg_hdr.msg_iov[0].iov_base;
  }

  size_t length(void) const
  {
    return msg_hdr.msg_iov[0].iov_len;
  }

  void ensureCapacity(size_t capacity)
  {
    if (capacity > iov_capacity)
    {
      void *resized = realloc(iov_storage, capacity);
      if (resized == nullptr)
      {
        fprintf(stderr, "quicperf_udp_buffer_realloc_failed requested=%zu\n", capacity);
        abort();
      }
      iov_storage = resized;
      iov_capacity = capacity;
    }
    msg_hdr.msg_iov[0].iov_base = iov_storage;
  }

  void setLength(size_t length)
  {
    msg_hdr.msg_iov[0].iov_len = length;
    msg_len = length;
  }

  void clearUdpSegmentSize(void)
  {
    udp_segment_size = 0;
    msg_hdr.msg_control = nullptr;
    msg_hdr.msg_controllen = 0;
  }

  void reset(void)
  {
    msg_len = 0;
    path = 0;
    msg_hdr.msg_namelen = sizeof(struct sockaddr_storage);
    msg_hdr.msg_iov[0].iov_base = iov_storage;
    clearUdpSegmentSize();
    setLength(MAX_IPV6_UDP_PACKET_SIZE);
  }

  void enableRecvControl(void)
  {
    memset(control, 0, sizeof(control));
    msg_hdr.msg_control = control;
    msg_hdr.msg_controllen = sizeof(control);
  }

  void setUdpSegmentSize(uint16_t segmentSize)
  {
    if (segmentSize == 0)
    {
      clearUdpSegmentSize();
      return;
    }
    udp_segment_size = segmentSize;
    memset(control, 0, sizeof(control));
    msg_hdr.msg_control = control;
    msg_hdr.msg_controllen = CMSG_SPACE(sizeof(segmentSize));
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg_hdr);
    cmsg->cmsg_level = IPPROTO_UDP;
    cmsg->cmsg_type = UDP_SEGMENT;
    cmsg->cmsg_len = CMSG_LEN(sizeof(segmentSize));
    memcpy(CMSG_DATA(cmsg), &segmentSize, sizeof(segmentSize));
  }

  uint16_t udpSegmentSize(void) const
  {
    return udp_segment_size;
  }

  uint64_t udpPacketCount(void) const
  {
    size_t packetLength = length();
    if (udp_segment_size == 0)
    {
      return packetLength > 0 ? 1 : 0;
    }
    return (packetLength + udp_segment_size - 1) / udp_segment_size;
  }

  uint16_t receivedGroSegmentSize(void) const
  {
    for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(const_cast<struct msghdr *>(&msg_hdr));
         cmsg != nullptr;
         cmsg = CMSG_NXTHDR(const_cast<struct msghdr *>(&msg_hdr), cmsg))
    {
      if (cmsg->cmsg_level == IPPROTO_UDP && cmsg->cmsg_type == UDP_GRO &&
          cmsg->cmsg_len >= CMSG_LEN(sizeof(uint16_t)))
      {
        uint16_t segmentSize = 0;
        memcpy(&segmentSize, CMSG_DATA(cmsg), sizeof(segmentSize));
        return segmentSize;
      }
    }
    return 0;
  }

  bool sameAddressAs(const UDPContext& other) const
  {
    return msg_hdr.msg_namelen == other.msg_hdr.msg_namelen &&
           memcmp(msg_hdr.msg_name, other.msg_hdr.msg_name, msg_hdr.msg_namelen) == 0;
  }

  void copyInIov(struct iovec& opposingVec)
  {
    ensureCapacity(opposingVec.iov_len);
    msg_len = opposingVec.iov_len;
    msg_hdr.msg_iov[0].iov_len = opposingVec.iov_len;
    clearUdpSegmentSize();

    memcpy(buffer(), opposingVec.iov_base, msg_len);
  }

  void copyInIovs(const struct iovec *iov, size_t iovlen)
  {
    size_t totalLength = 0;
    for (size_t i = 0; i < iovlen; ++i)
    {
      totalLength += iov[i].iov_len;
    }
    ensureCapacity(totalLength);
    uint8_t *out = buffer();
    for (size_t i = 0; i < iovlen; ++i)
    {
      memcpy(out, iov[i].iov_base, iov[i].iov_len);
      out += iov[i].iov_len;
    }
    setLength(totalLength);
    clearUdpSegmentSize();
  }

  void copyInAddress(const struct sockaddr *destination)
  {
    memcpy(address(), destination, sizeof(struct sockaddr_in6));
    msg_hdr.msg_namelen = sizeof(struct sockaddr_in6);
  }

  void copyInPacket(const struct sockaddr *sourceAddress, socklen_t sourceAddressLen, const void *payload, size_t payloadLength)
  {
    memcpy(address(), sourceAddress, sourceAddressLen);
    msg_hdr.msg_namelen = sourceAddressLen;
    ensureCapacity(payloadLength);
    memcpy(buffer(), payload, payloadLength);
    setLength(payloadLength);
    clearUdpSegmentSize();
  }

  void copyFrom(const UDPContext& source)
  {
    size_t sourceLength = source.length();
    ensureCapacity(sourceLength);
    memcpy(address(), source.address(), source.msg_hdr.msg_namelen);
    msg_hdr.msg_namelen = source.msg_hdr.msg_namelen;
    memcpy(buffer(), source.msg_hdr.msg_iov[0].iov_base, sourceLength);
    setLength(sourceLength);
    path = source.path;
    if (source.udp_segment_size != 0)
    {
      setUdpSegmentSize(source.udp_segment_size);
    }
    else
    {
      clearUdpSegmentSize();
    }
  }

  void appendPayloadFrom(const UDPContext& source)
  {
    size_t originalLength = length();
    size_t sourceLength = source.length();
    ensureCapacity(originalLength + sourceLength);
    memcpy(buffer() + originalLength, source.msg_hdr.msg_iov[0].iov_base, sourceLength);
    setLength(originalLength + sourceLength);
  }

  void setExternalView(const struct sockaddr *sourceAddress, socklen_t sourceAddressLen, void *payload, size_t payloadLength)
  {
    memcpy(address(), sourceAddress, sourceAddressLen);
    msg_hdr.msg_namelen = sourceAddressLen;
    msg_hdr.msg_iov[0].iov_base = payload;
    setLength(payloadLength);
    clearUdpSegmentSize();
  }
};

struct MultiUDPContext {

  constexpr static uint16_t batchSize = benchmarkUdpBatchSize;

  UDPContext msgs[batchSize];
  uint16_t count;
  uint16_t sendsInFlight;
  uint64_t udpPacketsInFlight;

  MultiUDPContext()
  {
    count = batchSize; // reset every slot once
    reset();
  }

  UDPContext *nextPacket(void)
  {
    return (count < batchSize ? &msgs[count++] : NULL);
  }

  bool isFull(void)
  {
    return (count == batchSize);
  }

  // Slots from count on are already reset: packets are only written at
  // msgs[count], and the filters below reset the slots they release.
  void reset(void)
  {
    for (uint16_t i = 0; i < count; i++)
    {
      msgs[i].reset();
    }

    count = 0;
    sendsInFlight = 0;
    udpPacketsInFlight = 0;
  }

  void filterDroppedPackets(bool (*shouldDrop)(void *), void *opaque)
  {
    uint16_t write = 0;
    for (uint16_t read = 0; read < count; ++read)
    {
      if (shouldDrop(opaque))
      {
        continue;
      }
      if (write != read)
      {
        msgs[write].copyFrom(msgs[read]);
      }
      ++write;
    }
    for (uint16_t i = write; i < count; ++i)
    {
      msgs[i].reset();
    }
    count = write;
  }

  void coalesceGsoPackets(void)
  {
    if (!benchmarkUdpGsoEnabled() || count < 2)
    {
      return;
    }

    uint16_t configuredMaxSegments = benchmarkUdpGsoMaxSegments();
    uint16_t write = 0;
    for (uint16_t read = 0; read < count;)
    {
      if (write != read)
      {
        msgs[write].copyFrom(msgs[read]);
      }

      UDPContext& current = msgs[write];
      uint16_t segmentSize = static_cast<uint16_t>(current.length());
      uint16_t segments = 1;
      ++read;

      if (current.udpSegmentSize() == 0 && segmentSize > 0 && segmentSize <= MAX_IPV6_UDP_PACKET_SIZE)
      {
        uint16_t maxSegments = std::min<uint16_t>(configuredMaxSegments,
                                                  std::max<uint16_t>(1, static_cast<uint16_t>(MAX_IPV6_UDP_GSO_PAYLOAD_SIZE / segmentSize)));
        while (read < count &&
               segments < maxSegments &&
               msgs[read].udpSegmentSize() == 0 &&
               msgs[read].length() == segmentSize &&
               current.length() + segmentSize <= MAX_IPV6_UDP_GSO_BUFFER_SIZE &&
               current.length() + segmentSize <= MAX_IPV6_UDP_GSO_PAYLOAD_SIZE &&
               current.path == msgs[read].path &&
               current.sameAddressAs(msgs[read]))
        {
          current.appendPayloadFrom(msgs[read]);
          ++segments;
          ++read;
        }
        if (segments > 1)
        {
          current.setUdpSegmentSize(segmentSize);
        }
      }

      ++write;
    }

    for (uint16_t i = write; i < count; ++i)
    {
      msgs[i].reset();
    }
    count = write;
  }
};

struct Timeout {

  struct __kernel_timespec timeout = {}; // same as struct timespec;

  void setTimeout(uint32_t microseconds)
  {
    timeout = {};

    if (microseconds > 0)
    {
      timeout.tv_sec = microseconds / 1'000'000;
      timeout.tv_nsec = (microseconds % 1'000'000) * 1000;
    }
  }

  float timeoutInSeconds(void)
  {
    return ((double)timeout.tv_sec + (double)timeout.tv_nsec / (double)1'000'000'000);
  }
};

struct NetworkPathEndpoint {
  struct in6_addr address;
  uint16_t port;
};

// One endpoint per address, each on an ephemeral port.
static inline std::vector<NetworkPathEndpoint> networkPathEndpoints(const std::vector<struct in6_addr>& addresses)
{
  std::vector<NetworkPathEndpoint> endpoints;
  for (const struct in6_addr& address : addresses)
  {
    endpoints.push_back(NetworkPathEndpoint{address, 0});
  }
  return endpoints;
}

template <Mode mode>
class NetworkHub {
private:

  constexpr static bool usesIouring = mode & Mode::iouring;
  constexpr static uint16_t iouringBufferGroup = 7;
  constexpr static uint32_t defaultIouringRecvBufferCount = 1024;
  constexpr static uint32_t lifecycleIouringRecvBufferCount = 64;
  constexpr static uint32_t defaultIouringSqEntries = 16'000;
  constexpr static uint32_t defaultIouringCqEntries = 32'768;
  constexpr static uint32_t lifecycleIouringSqEntries = 1024;
  constexpr static uint32_t lifecycleIouringCqEntries = 2048;
  constexpr static uint32_t iouringMaxPendingRecvPackets = 1024;
  constexpr static uint32_t iouringCompletionBatchLimit = 2048;
  constexpr static uint32_t iouringPendingRecvDeliveryLimit = 64;
  constexpr static uint32_t iouringRecvCqeDeliveryLimit = 64;
  constexpr static size_t iouringRecvControlSize = CMSG_SPACE(sizeof(uint16_t));
  constexpr static size_t iouringRecvBufferSize = sizeof(struct io_uring_recvmsg_out) + sizeof(struct sockaddr_storage) + iouringRecvControlSize + MAX_IPV6_UDP_GSO_BUFFER_SIZE;

  struct io_uring ring;
  std::vector<std::unique_ptr<UDPSocket>> sockets; // one per path, index = path
  std::vector<NetworkPathCounters> pathCounters;   // one per path, index = path

  void setCallbackData(struct io_uring_sqe *sqe, uint8_t op, void *data)
  {
    sqe->user_data = ((uint64_t)op << 48) | (uint64_t)data;
  }

  MultiUDPContext recvContext; // for syscall recv-ing
  // sendmmsg reads struct mmsghdr entries; UDPContext is larger, so the send
  // headers are copied here instead of passing the UDPContext array.
  std::array<struct mmsghdr, MultiUDPContext::batchSize> sendHeaders;
  std::vector<struct pollfd> recvPollFds; // syscall: one per path
  Timeout recvTimeout;
  struct io_uring_buf_ring *iouringRecvRing = nullptr;
  std::vector<void *> iouringRecvBuffers;
  struct msghdr iouringRecvMsg = {};
  UDPContext iouringRecvView;
  UDPContext splitRecvView;
  std::vector<uint8_t> iouringRecvArmed; // per path
  int iouringRecvRingMask = 0;
  uint64_t impairmentPacketOrdinal = 0;
  uint64_t iouringPendingSendSqes = 0;
  uint64_t iouringOutstandingSendSqes = 0;
  uint64_t iouringSendCompletionEpoch = 0;
  bool iouringProcessingCqes = false;

  struct PendingIouringRecvPacket {
    sockaddr_storage address = {};
    socklen_t addressLen = 0;
    std::vector<uint8_t> payload;
    uint16_t groSegmentSize = 0;
    uint16_t path = 0;
  };

  std::deque<PendingIouringRecvPacket> pendingIouringRecvPackets;

  uint32_t iouringRecvBufferCountForInstance(void) const
  {
    if constexpr (mode & Mode::client)
    {
      if (benchmarkIsConnect() || benchmarkIsResumedConnect() || benchmarkIsIdleFootprint())
      {
        return lifecycleIouringRecvBufferCount;
      }
    }
    return defaultIouringRecvBufferCount;
  }

  uint32_t iouringSqEntriesForInstance(void) const
  {
    if constexpr (mode & Mode::client)
    {
      if (benchmarkIsConnect() || benchmarkIsResumedConnect() || benchmarkIsIdleFootprint())
      {
        return lifecycleIouringSqEntries;
      }
    }
    return defaultIouringSqEntries;
  }

  uint32_t iouringCqEntriesForInstance(void) const
  {
    if constexpr (mode & Mode::client)
    {
      if (benchmarkIsConnect() || benchmarkIsResumedConnect() || benchmarkIsIdleFootprint())
      {
        return lifecycleIouringCqEntries;
      }
    }
    return defaultIouringCqEntries;
  }

  [[noreturn]] void failIouringSetup(const char *step, int result)
  {
    fprintf(stderr, "quicperf_iouring_setup_failed network_profile=%s step=%s result=%d errno=%d\n",
            benchmarkNetworkProfile, step, result, errno);
    abort();
  }

  void setupIouringRecvRing(void)
  {
    int err = 0;
    const uint32_t recvBufferCount = iouringRecvBufferCountForInstance();
    iouringRecvRing = io_uring_setup_buf_ring(&ring, recvBufferCount, iouringBufferGroup, 0, &err);
    if (iouringRecvRing == nullptr)
    {
      failIouringSetup("setup_buf_ring", err);
    }

    iouringRecvRingMask = io_uring_buf_ring_mask(recvBufferCount);
    iouringRecvBuffers.resize(recvBufferCount, nullptr);
    for (uint32_t i = 0; i < recvBufferCount; ++i)
    {
      void *buffer = nullptr;
      if (posix_memalign(&buffer, 64, iouringRecvBufferSize) != 0)
      {
        failIouringSetup("alloc_recv_buffer", -ENOMEM);
      }
      iouringRecvBuffers[i] = buffer;
      io_uring_buf_ring_add(iouringRecvRing, buffer, iouringRecvBufferSize,
                            static_cast<unsigned short>(i), iouringRecvRingMask, static_cast<int>(i));
    }
    io_uring_buf_ring_advance(iouringRecvRing, static_cast<int>(recvBufferCount));

    memset(&iouringRecvMsg, 0, sizeof(iouringRecvMsg));
    iouringRecvMsg.msg_namelen = sizeof(struct sockaddr_storage);
    iouringRecvMsg.msg_controllen = iouringRecvControlSize;
  }

  void recycleIouringRecvBuffer(uint16_t bid)
  {
    if (bid >= iouringRecvBuffers.size() || iouringRecvBuffers[bid] == nullptr)
    {
      return;
    }

    io_uring_buf_ring_add(iouringRecvRing, iouringRecvBuffers[bid], iouringRecvBufferSize,
                          bid, iouringRecvRingMask, 0);
    io_uring_buf_ring_advance(iouringRecvRing, 1);
  }

  // Arms a multishot receive on every path that lacks one. Returns whether any
  // receive was armed. The fixed-file index and the callback data are the path.
  bool armIouringRecv(void)
  {
    bool armed = false;
    for (uint16_t path = 0; path < iouringRecvArmed.size(); ++path)
    {
      if (!iouringRecvArmed[path])
      {
        struct io_uring_sqe *sqe = io_uring_get_sqe(&ring);
        if (sqe == nullptr)
        {
          submitIouring(); // queued sends filled the queue: submit them to make room
          sqe = io_uring_get_sqe(&ring);
        }
        if (sqe == nullptr)
        {
          failIouringSetup("get_recv_sqe", -ENOMEM);
        }

        io_uring_prep_recvmsg_multishot(sqe, path, &iouringRecvMsg, 0);
        sqe->flags |= IOSQE_FIXED_FILE | IOSQE_BUFFER_SELECT;
        sqe->buf_group = iouringBufferGroup;
        setCallbackData(sqe, IORING_OP_RECVMSG, reinterpret_cast<void *>(static_cast<uintptr_t>(path)));
        iouringRecvArmed[path] = 1;
        armed = true;
      }
    }
    return armed;
  }

  static uint16_t recvPathFromCallback(void *callbackData)
  {
    return static_cast<uint16_t>(reinterpret_cast<uintptr_t>(callbackData));
  }

  uint16_t iouringGroSegmentSize(struct io_uring_recvmsg_out *out)
  {
    for (struct cmsghdr *cmsg = io_uring_recvmsg_cmsg_firsthdr(out, &iouringRecvMsg);
         cmsg != nullptr;
         cmsg = io_uring_recvmsg_cmsg_nexthdr(out, &iouringRecvMsg, cmsg))
    {
      if (cmsg->cmsg_level == IPPROTO_UDP && cmsg->cmsg_type == UDP_GRO &&
          cmsg->cmsg_len >= CMSG_LEN(sizeof(uint16_t)))
      {
        uint16_t segmentSize = 0;
        memcpy(&segmentSize, CMSG_DATA(cmsg), sizeof(segmentSize));
        return segmentSize;
      }
    }
    return 0;
  }

  template <typename Consumer>
  void deliverReceivedPacket(UDPContext& view, uint16_t path, const struct sockaddr *sourceAddress, socklen_t sourceAddressLen,
                             void *payload, size_t payloadLength, uint16_t groSegmentSize, Consumer& msgConsumer)
  {
    view.path = path;
    pathCounters[path].bytesReceived += payloadLength;
    if (groSegmentSize == 0 || payloadLength <= groSegmentSize)
    {
      view.setExternalView(sourceAddress, sourceAddressLen, payload, payloadLength);
      benchmarkRecordUdpPacketsReceived(1);
      ++pathCounters[path].packetsReceived;
      msgConsumer(&view);
      return;
    }

    uint64_t delivered = 0;
    for (size_t offset = 0; offset < payloadLength; offset += groSegmentSize)
    {
      size_t segmentLength = std::min<size_t>(groSegmentSize, payloadLength - offset);
      view.setExternalView(sourceAddress, sourceAddressLen,
                           static_cast<uint8_t *>(payload) + offset, segmentLength);
      msgConsumer(&view);
      ++delivered;
    }
    benchmarkRecordUdpPacketsReceived(delivered);
    pathCounters[path].packetsReceived += delivered;
  }

  // recvmmsg on one path socket, delivering each received packet with its path.
  // Returns the recvmmsg result; errno is left as recvmmsg set it.
  template <typename Consumer>
  int recvBatchFromPath(uint16_t path, int flags, Consumer& msgConsumer)
  {
    for (uint16_t i = 0; i < MultiUDPContext::batchSize; ++i)
    {
      recvContext.msgs[i].ensureCapacity(MAX_IPV6_UDP_GSO_BUFFER_SIZE);
      recvContext.msgs[i].setLength(MAX_IPV6_UDP_GSO_BUFFER_SIZE);
      recvContext.msgs[i].enableRecvControl();
    }

    std::array<struct mmsghdr, MultiUDPContext::batchSize> recvHeaders = {};
    for (uint16_t i = 0; i < MultiUDPContext::batchSize; ++i)
    {
      recvHeaders[i].msg_hdr = recvContext.msgs[i].msg_hdr;
    }

    int result = recvmmsg(sockets[path]->fd, recvHeaders.data(), MultiUDPContext::batchSize, flags, NULL);

    for (int i = 0; i < result; i++)
    {
      UDPContext *packet = &recvContext.msgs[i];
      packet->msg_hdr.msg_namelen = recvHeaders[i].msg_hdr.msg_namelen;
      packet->msg_hdr.msg_controllen = recvHeaders[i].msg_hdr.msg_controllen;
      packet->msg_hdr.msg_flags = recvHeaders[i].msg_hdr.msg_flags;
      packet->msg_len = recvHeaders[i].msg_len;
      deliverReceivedPacket(splitRecvView,
                            path,
                            packet->address(),
                            packet->msg_hdr.msg_namelen,
                            packet->buffer(),
                            packet->msg_len,
                            packet->receivedGroSegmentSize(),
                            msgConsumer);
      packet->reset();
    }
    return result;
  }

  template <typename Handler>
  bool consumeIouringRecvCqe(struct io_uring_cqe *cqe, uint16_t path, Handler&& handler)
  {
    if ((cqe->flags & IORING_CQE_F_MORE) == 0)
    {
      iouringRecvArmed[path] = 0;
    }

    if ((cqe->flags & IORING_CQE_F_BUFFER) == 0)
    {
      return false;
    }

    uint16_t bid = static_cast<uint16_t>(cqe->flags >> IORING_CQE_BUFFER_SHIFT);
    if (bid >= iouringRecvBuffers.size())
    {
      return false;
    }

    bool delivered = false;
    void *buffer = iouringRecvBuffers[bid];
    if (cqe->res > 0)
    {
      struct io_uring_recvmsg_out *out = io_uring_recvmsg_validate(buffer, cqe->res, &iouringRecvMsg);
      if (out != nullptr && out->payloadlen <= MAX_IPV6_UDP_GSO_BUFFER_SIZE)
      {
        handler(reinterpret_cast<const struct sockaddr *>(io_uring_recvmsg_name(out)),
                out->namelen,
                io_uring_recvmsg_payload(out, &iouringRecvMsg),
                out->payloadlen,
                iouringGroSegmentSize(out));
        delivered = true;
      }
    }

    recycleIouringRecvBuffer(bid);
    return delivered;
  }

  template <typename Consumer>
  bool handleIouringRecvCqe(struct io_uring_cqe *cqe, uint16_t path, Consumer& msgConsumer)
  {
    return consumeIouringRecvCqe(cqe, path, [&](const struct sockaddr *sourceAddress,
                                          socklen_t sourceAddressLen,
                                          void *payload,
                                          size_t payloadLength,
                                          uint16_t groSegmentSize) {
      deliverReceivedPacket(iouringRecvView,
                            path,
                            sourceAddress,
                            sourceAddressLen,
                            payload,
                            payloadLength,
                            groSegmentSize,
                            msgConsumer);
    });
  }

  void queueIouringRecvCqe(struct io_uring_cqe *cqe, uint16_t path)
  {
    if (pendingIouringRecvPackets.size() >= iouringMaxPendingRecvPackets)
    {
      return;
    }
    consumeIouringRecvCqe(cqe, path, [&](const struct sockaddr *sourceAddress,
                                   socklen_t sourceAddressLen,
                                   void *payload,
                                   size_t payloadLength,
                                   uint16_t groSegmentSize) {
      auto& packet = pendingIouringRecvPackets.emplace_back();
      memcpy(&packet.address, sourceAddress, sourceAddressLen);
      packet.addressLen = sourceAddressLen;
      packet.payload.resize(payloadLength);
      memcpy(packet.payload.data(), payload, payloadLength);
      packet.groSegmentSize = groSegmentSize;
      packet.path = path;
    });
  }

  template <typename Consumer>
  bool deliverPendingIouringRecvPackets(Consumer& msgConsumer)
  {
    bool delivered = false;
    uint32_t deliveredCount = 0;
    while (!pendingIouringRecvPackets.empty() &&
           deliveredCount < iouringPendingRecvDeliveryLimit)
    {
      PendingIouringRecvPacket packet = std::move(pendingIouringRecvPackets.front());
      pendingIouringRecvPackets.pop_front();
      deliverReceivedPacket(splitRecvView,
                            packet.path,
                            reinterpret_cast<const struct sockaddr *>(&packet.address),
                            packet.addressLen,
                            packet.payload.data(),
                            packet.payload.size(),
                            packet.groSegmentSize,
                            msgConsumer);
      delivered = true;
      ++deliveredCount;
    }
    return delivered;
  }

  // A failed send means packets the benchmark believes it sent never left; the
  // run is not measurable, so it stops instead of continuing silently.
  [[noreturn]] static void failSend(const char *backend, int error)
  {
    fprintf(stderr, "quicperf_send_failed backend=%s errno=%d message=%s\n", backend, error, strerror(error));
    abort();
  }

  void handleIouringSendCqe(void *callbackBuffer, int result)
  {
    ++iouringSendCompletionEpoch;
    if (iouringOutstandingSendSqes > 0)
    {
      --iouringOutstandingSendSqes;
    }
    if (result < 0)
    {
      failSend("iouring", -result);
    }
    if (callbackBuffer)
    {
      MultiUDPContext *packets = (MultiUDPContext *)callbackBuffer;
      if (packets->sendsInFlight > 0 && --packets->sendsInFlight == 0)
      {
        benchmarkRecordUdpPacketsSent(packets->udpPacketsInFlight);
        packets->reset();
        sendPool.relinquish(packets);
      }
    }
  }

public:

  alignas(64) uint8_t junk[benchmarkAppChunkSize];

  Pool<MultiUDPContext> sendPool;

  UDPSocket& socket(uint16_t path = 0)
  {
    return *sockets[path];
  }

  uint16_t pathCount(void) const
  {
    return static_cast<uint16_t>(sockets.size());
  }

  // The path whose socket is bound to this address and port. A library may
  // not know the local address of path 0 yet, and leaves it unset. The path
  // sockets are IPv6, so an address of another family matches none.
  uint16_t pathForLocalAddress(const struct sockaddr *local)
  {
    uint16_t found = 0;
    if (local != nullptr && local->sa_family != AF_UNSPEC)
    {
      const struct sockaddr_in6 *wanted = reinterpret_cast<const struct sockaddr_in6 *>(local);
      bool matched = false;
      for (uint16_t path = 0; path < pathCount() && !matched; ++path)
      {
        const struct sockaddr_in6 *bound = socket(path).template address<struct sockaddr_in6>();
        matched = local->sa_family == AF_INET6 && bound->sin6_port == wanted->sin6_port &&
                  IN6_ARE_ADDR_EQUAL(&bound->sin6_addr, &wanted->sin6_addr);
        found = matched ? path : 0;
      }
      if (!matched)
      {
        fprintf(stderr, "quicperf: a packet leaves from port %u, which no path socket is bound to\n", ntohs(wanted->sin6_port));
        abort();
      }
    }
    return found;
  }

  const NetworkPathCounters& countersForPath(uint16_t path) const
  {
    return pathCounters[path];
  }

  uint32_t debugSendPoolAvailable(void)
  {
    return sendPool.howManyLeft();
  }

  uint64_t debugPendingSendSqes(void) const
  {
    return iouringPendingSendSqes;
  }

  uint64_t debugOutstandingSendSqes(void) const
  {
    return iouringOutstandingSendSqes;
  }

  uint64_t debugSendCompletionEpoch(void) const
  {
    return iouringSendCompletionEpoch;
  }

  uint32_t debugSqReady(void) const
  {
    if constexpr (usesIouring)
    {
      return io_uring_sq_ready(const_cast<struct io_uring *>(&ring));
    }
    return 0;
  }

  uint32_t debugCqReady(void) const
  {
    if constexpr (usesIouring)
    {
      return io_uring_cq_ready(const_cast<struct io_uring *>(&ring));
    }
    return 0;
  }

  bool iouringSendQueueSaturated(uint64_t limit) const
  {
    if constexpr (usesIouring)
    {
      return iouringOutstandingSendSqes >= limit;
    }
    else
    {
      (void)limit;
      return false;
    }
  }

  // One UDP socket per path; path i is bound to endpoints[i].
  explicit NetworkHub(const std::vector<NetworkPathEndpoint>& endpoints)
      : recvTimeout(),
        sendPool(50)
  {
    if (endpoints.empty() || endpoints.size() > UINT16_MAX)
    {
      fprintf(stderr, "quicperf_network_paths_invalid count=%zu\n", endpoints.size());
      abort();
    }
    for (const NetworkPathEndpoint& endpoint : endpoints)
    {
      sockets.emplace_back(std::make_unique<UDPSocket>(endpoint.address, endpoint.port));
      pathCounters.emplace_back();
      recvPollFds.push_back({.fd = sockets.back()->fd, .events = POLLIN, .revents = 0});
    }

    if constexpr (mode & Mode::server)
    {
      RAND_bytes(junk, sizeof(junk));
    }

    if constexpr (usesIouring)
    {
      std::vector<int> fds;
      for (const auto& pathSocket : sockets)
      {
        int flags = fcntl(pathSocket->fd, F_GETFL, 0);
        if (flags >= 0)
        {
          fcntl(pathSocket->fd, F_SETFL, flags | O_NONBLOCK);
        }
        fds.push_back(pathSocket->fd);
      }

      struct io_uring_params params = {};
      params.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_COOP_TASKRUN | IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_CQSIZE;
      params.cq_entries = iouringCqEntriesForInstance();

      int result = io_uring_queue_init_params(iouringSqEntriesForInstance(), &ring, &params);
      if (result < 0)
      {
        failIouringSetup("queue_init", result);
      }

      result = io_uring_register_files(&ring, fds.data(), static_cast<unsigned>(fds.size()));
      if (result < 0)
      {
        failIouringSetup("register_files", result);
      }

      iouringRecvArmed.assign(sockets.size(), 0);
      setupIouringRecvRing();
      armIouringRecv();
      submitIouring();
    }

    if constexpr (mode & Mode::server)
    {
      for (const auto& pathSocket : sockets)
      {
        listen(pathSocket->fd, SOMAXCONN);
      }
    }
  }

  explicit NetworkHub(uint16_t port)
      : NetworkHub(std::vector<NetworkPathEndpoint>{{localAddress, port}})
  {
  }

  ~NetworkHub()
  {
    if constexpr (usesIouring)
    {
      if (iouringRecvRing != nullptr)
      {
        io_uring_free_buf_ring(&ring, iouringRecvRing, static_cast<unsigned int>(iouringRecvBuffers.size()), iouringBufferGroup);
      }
      for (void *buffer : iouringRecvBuffers)
      {
        free(buffer);
      }
    }

    if constexpr (usesIouring)
    {
      io_uring_queue_exit(&ring);
    }

    for (const auto& pathSocket : sockets)
    {
      close(pathSocket->fd);
    }
  }

  bool shouldDropBenchmarkPacket(void)
  {
    if (!benchmarkIsLossRecovery() || benchmarkLossDropEveryPackets == 0)
    {
      return false;
    }

    const uint64_t ordinal = ++impairmentPacketOrdinal;
    if (ordinal <= benchmarkLossWarmupPackets)
    {
      return false;
    }
    return ((ordinal - benchmarkLossWarmupPackets) % benchmarkLossDropEveryPackets) == 0;
  }

  static bool shouldDropBenchmarkPacketThunk(void *opaque)
  {
    return static_cast<NetworkHub *>(opaque)->shouldDropBenchmarkPacket();
  }

  [[noreturn]] void failInvalidSendPath(uint16_t path)
  {
    fprintf(stderr, "quicperf_send_path_invalid path=%u paths=%zu\n", static_cast<unsigned>(path), sockets.size());
    abort();
  }

  // Kept inline: adapters call it once per small batch, and without the hint
  // GCC 13 stops inlining it once it handles several paths (xquicperf
  // syscall download loses about 3%).
  [[gnu::always_inline]] inline void sendBatch(MultiUDPContext *packets)
  {
    if (benchmarkIsLossRecovery())
    {
      packets->filterDroppedPackets(&NetworkHub::shouldDropBenchmarkPacketThunk, this);
    }
    packets->coalesceGsoPackets();
    if (packets->count == 0)
    {
      packets->reset();
      sendPool.relinquish(packets);
      return;
    }

    if constexpr (mode & Mode::syscall)
    {
      uint16_t sent = 0;
      while (sent < packets->count)
      {
        // One sendmmsg per run of consecutive messages on the same path.
        const uint16_t path = packets->msgs[sent].path;
        if (unlikely(path >= sockets.size()))
        {
          failInvalidSendPath(path);
        }
        uint16_t runEnd = sent + 1;
        while (runEnd < packets->count && packets->msgs[runEnd].path == path)
        {
          ++runEnd;
        }
        for (uint16_t i = sent; i < runEnd; ++i)
        {
          sendHeaders[i - sent].msg_hdr = packets->msgs[i].msg_hdr;
        }
        benchmarkRecordUdpSendSyscalls(1);
        int result = sendmmsg(sockets[path]->fd, sendHeaders.data(), runEnd - sent, 0);
        if (result <= 0)
        {
          failSend("syscall", result < 0 ? errno : EIO);
        }
        uint64_t udpPackets = 0;
        for (int i = 0; i < result; ++i)
        {
          udpPackets += packets->msgs[sent + i].udpPacketCount();
          pathCounters[path].bytesSent += packets->msgs[sent + i].length();
        }
        benchmarkRecordUdpPacketsSent(udpPackets);
        pathCounters[path].packetsSent += udpPackets;
        sent += static_cast<uint16_t>(result);
      }

      packets->reset();
      sendPool.relinquish(packets);
    }
    else
    {
      struct io_uring_sqe *sqe;
      packets->sendsInFlight = 0;

      // printf("(A) sqe space left = %ld\n", *(ring.sq.kring_entries) - io_uring_sq_ready(&ring));

      for (uint16_t i = 0; i < packets->count; i++)
      {
        struct msghdr& msg = packets->msgs[i].msg_hdr;
        const uint16_t path = packets->msgs[i].path;
        if (unlikely(path >= sockets.size()))
        {
          failInvalidSendPath(path);
        }

        sqe = io_uring_get_sqe(&ring);
        if (sqe == nullptr)
        {
          flush();
          sqe = io_uring_get_sqe(&ring);
        }
        if (sqe == nullptr)
        {
          failIouringSetup("get_send_sqe", -ENOMEM);
        }
        io_uring_prep_sendmsg(sqe, path, &msg, 0);
        io_uring_sqe_set_flags(sqe, IOSQE_FIXED_FILE);
        setCallbackData(sqe, IORING_OP_SENDMSG, packets);
        ++packets->sendsInFlight;
        packets->udpPacketsInFlight += packets->msgs[i].udpPacketCount();
        pathCounters[path].packetsSent += packets->msgs[i].udpPacketCount();
        pathCounters[path].bytesSent += packets->msgs[i].length();
        ++iouringPendingSendSqes;
        ++iouringOutstandingSendSqes;
      }
      if (packets->sendsInFlight == 0)
      {
        packets->reset();
        sendPool.relinquish(packets);
      }

      // printf("(B) sqe space left = %ld\n", *(ring.sq.kring_entries) - io_uring_sq_ready(&ring));
    }
  }

  // Every io_uring submit goes through here: a submit that carries queued send
  // SQEs is one send syscall, whichever caller triggers it. EBUSY (completion
  // ring full), EAGAIN and EINTR leave the queue for the next submit; any other
  // error is a harness bug.
  void submitIouring(void)
  {
    const bool hasPendingSend = iouringPendingSendSqes > 0;
    const int result = io_uring_submit(&ring);
    if (result >= 0)
    {
      if (hasPendingSend)
      {
        benchmarkRecordUdpSendSyscalls(1);
        iouringPendingSendSqes = 0;
      }
    }
    else if (result != -EBUSY && result != -EAGAIN && result != -EINTR)
    {
      failIouringSetup("submit", result);
    }
  }

  void flush(void)
  {
    if constexpr (usesIouring)
    {
      armIouringRecv();
      if (io_uring_sq_ready(&ring) > 0)
      {
        submitIouring();
      }
    }
  }

  void drainSendCompletions(void)
  {
    if constexpr (usesIouring)
    {
      flush();
      if (iouringProcessingCqes)
      {
        return;
      }
      for (int i = 0; i < 8; ++i)
      {
        io_uring_get_events(&ring);
        struct io_uring_cqe *cqe = nullptr;
        if (io_uring_peek_cqe(&ring, &cqe) < 0)
        {
          break;
        }

        uint32_t head = 0;
        uint32_t count = 0;
        io_uring_for_each_cqe(&ring, head, cqe)
        {
          if (count >= iouringCompletionBatchLimit)
          {
            break;
          }
          uint64_t user_data = (uint64_t)io_uring_cqe_get_data(cqe);
          int op = static_cast<int>(user_data >> 48);
          void *callbackBuffer = reinterpret_cast<void *>((user_data << 16) >> 16);
          if (op == IORING_OP_SENDMSG)
          {
            handleIouringSendCqe(callbackBuffer, cqe->res);
          }
          else if (op == IORING_OP_RECVMSG)
          {
            if (pendingIouringRecvPackets.size() >= iouringMaxPendingRecvPackets)
            {
              break;
            }
            queueIouringRecvCqe(cqe, recvPathFromCallback(callbackBuffer));
          }
          ++count;
        }
        if (count == 0)
        {
          break;
        }
        io_uring_cq_advance(&ring, count);
        if (armIouringRecv())
        {
          flush();
        }
      }
    }
  }

  template <typename Consumer>
  bool recvmsgWithTimeout(int64_t timeoutus, Consumer&& msgConsumer) // timeout in microseconds
  {
    benchmarkRecordUdpRecvPoll();
    if constexpr (mode & Mode::syscall)
    {
      const int flags = MSG_WAITFORONE | MSG_DONTWAIT;
      if (timeoutus > 0)
      {
        int timeoutMs = static_cast<int>((timeoutus + 999) / 1000);
        int ready = poll(recvPollFds.data(), recvPollFds.size(), timeoutMs);
        if (ready == 0)
        {
          return true;
        }
        if (ready < 0)
        {
          if (errno == EINTR)
          {
            return true;
          }
          return false;
        }
      }

      bool received = false;
      bool failed = false;
      for (uint16_t path = 0; path < sockets.size(); ++path)
      {
        if (timeoutus > 0 && recvPollFds[path].revents == 0)
        {
          continue;
        }
        if (recvBatchFromPath(path, flags, msgConsumer) >= 0)
        {
          received = true;
        }
        else if (errno != EAGAIN && errno != EWOULDBLOCK)
        {
          failed = true;
        }
      }
      if (!received && !failed)
      {
        return timeoutus <= 0;
      }
    }
    else
    {
      armIouringRecv();

      // printf("unconsumed cqes = %ld\n", io_uring_cq_ready(&ring));
      // printf("unsubmitted sqes = %ld\n", io_uring_sq_ready(&ring));
      // printf("cqe space left = %ld\n", *(ring.cq.kring_entries) - io_uring_cq_ready(&ring));
      // if ((rand() % 250) == 0) printf("sqe space left = %ld\n", *(ring.sq.kring_entries) - io_uring_sq_ready(&ring));

      if (deliverPendingIouringRecvPackets(msgConsumer))
      {
        return false;
      }

      const uint64_t deadline = timeoutus > 0 ? timeNowUs() + static_cast<uint64_t>(timeoutus) : 0;
      while (true)
      {
        struct io_uring_cqe *cqe = nullptr;
        if (timeoutus <= 0)
        {
          flush();
          io_uring_get_events(&ring);
          if (io_uring_peek_cqe(&ring, &cqe) < 0)
          {
            return true;
          }
        }
        else
        {
          submitIouring();
          const uint64_t now = timeNowUs();
          if (now >= deadline)
          {
            return true;
          }
          recvTimeout.setTimeout(static_cast<int64_t>(deadline - now));
          if (io_uring_wait_cqe_timeout(&ring, &cqe, &recvTimeout.timeout) < 0)
          {
            return true;
          }
        }

        uint32_t head = 0;
        uint32_t count = 0;
        uint32_t deliveredRecvCqes = 0;
        bool deliveredPacket = false;
        iouringProcessingCqes = true;
        io_uring_for_each_cqe(&ring, head, cqe)
        {
          if (count >= iouringCompletionBatchLimit)
          {
            break;
          }
          ++count;
          uint64_t user_data = (uint64_t)io_uring_cqe_get_data(cqe);
          int op = static_cast<int>(user_data >> 48);
          void *callbackBuffer = reinterpret_cast<void *>((user_data << 16) >> 16);
          int result = cqe->res;

          switch (op)
          {
            case IORING_OP_RECVMSG:
              {
                const bool recvDelivered = handleIouringRecvCqe(cqe, recvPathFromCallback(callbackBuffer), msgConsumer);
                if (recvDelivered)
                {
                  ++deliveredRecvCqes;
                }
                deliveredPacket = recvDelivered || deliveredPacket;
                break;
              }
            case IORING_OP_SENDMSG:
              {
                // if (result < 0) printf("IORING_OP_SENDMMSG, result = %d\n", result);

                handleIouringSendCqe(callbackBuffer, result);

                break;
              }
            default:
              if (result < 0)
              {
                // printf("IORING_OP_SENDMSG, result = %d\n", result);
                // printf("unconsumed cqes = %ld\n", io_uring_cq_ready(&ring));
                // printf("unsubmitted sqes = %ld\n", io_uring_sq_ready(&ring));
                // printf("cqe space left = %ld\n", *(ring.cq.kring_entries) - io_uring_cq_ready(&ring));
                // printf("sqe space left = %ld\n", *(ring.sq.kring_entries) - io_uring_sq_ready(&ring));
              }
              break;
          }
          if (deliveredRecvCqes >= iouringRecvCqeDeliveryLimit)
          {
            break;
          }
        }
        iouringProcessingCqes = false;

        // uint32_t cqesAvailable = io_uring_cq_ready(&ring);

        io_uring_cq_advance(&ring, count);
        if constexpr (usesIouring)
        {
          if (armIouringRecv())
          {
            submitIouring();
          }
        }
        if (deliverPendingIouringRecvPackets(msgConsumer))
        {
          deliveredPacket = true;
        }
        if (deliveredPacket)
        {
          return false;
        }
        if (timeoutus <= 0)
        {
          return true;
        }
      }
    }

    return false;
  }
};
