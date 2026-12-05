// Copyright (c) 2012- PPSSPP Project.

// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License 2.0 for more details.

// A copy of the GPL 2.0 should have been included with the program.
// If not, see http://www.gnu.org/licenses/

// Official git repository and contact information can be found at
// https://github.com/hrydgard/ppsspp and http://www.ppsspp.org/.

// See P2PTunnel.h for what this does.
//
// Threads: the UI (and the emulator) call the functions in P2PTunnel.h, which only queue commands and
// read the status, under g_mutex. One tunnel thread does all the work: it owns the ICE agents, the KCP
// state and the TCP sockets. libjuice runs its own thread and calls back on it; those callbacks only
// put datagrams into a peer's inbox (under its own inboxMutex) and set atomics. They never take
// g_mutex, so the tunnel thread can call into libjuice while holding it.

#include "ppsspp_config.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "Common/Net/SocketCompat.h"
#include "Common/Data/Encoding/Base64.h"
#include "Common/Data/Encoding/Compression.h"
#include "Common/Log.h"
#include "Common/StringUtils.h"
#include "Common/System/Request.h"
#include "Common/Thread/ThreadUtil.h"
#include "Common/TimeUtil.h"
#include "Core/Config.h"
#include "Core/HLE/P2PTunnel.h"

#if PPSSPP_P2P_TUNNEL
// Linked statically everywhere (the MSVC project compiles its sources into Core).
#ifndef JUICE_STATIC
#define JUICE_STATIC
#endif
#include "ext/libjuice/include/juice/juice.h"
#include "ext/kcp/ikcp.h"
#ifdef _MSC_VER
// libjuice's random numbers come from BCryptGenRandom.
#pragma comment(lib, "bcrypt.lib")
#endif
#endif

namespace P2PTunnel {

bool IsEnabled() {
#if PPSSPP_P2P_TUNNEL
	return g_Config.bEnableWlan && g_Config.bEnableP2PTunnel;
#else
	return false;
#endif
}

Role GetRole() {
	return g_Config.iP2PRole == (int)Role::Client ? Role::Client : Role::Host;
}

std::string EffectiveAdhocServer() {
	return IsEnabled() ? std::string("127.0.0.1") : g_Config.sProAdhocServer;
}

bool ShouldRunBuiltInServer() {
	if (IsEnabled()) {
		// A client's listeners take the server ports, and it plays on the host's servers anyway.
		return GetRole() == Role::Host;
	}
	return g_Config.bEnableAdhocServer;
}

int EffectivePortOffset() {
	if (IsEnabled() && g_Config.iPortOffset == 0) {
		return 10000;
	}
	return g_Config.iPortOffset;
}

static const char *kCodePrefix = "PPSSPP-P2P1:";
static const int kMaxClients = 8;
static const size_t kMaxCodeLength = 16384;

std::string MakeCode(char kind, uint32_t nonce, int slot, const std::string &sdp) {
	std::string plain = StringFromFormat("%c\n%08x\n%d\n", kind, nonce, slot) + sdp;
	std::string compressed;
	if (!compress_string(plain, &compressed, 9))
		compressed = plain;
	return kCodePrefix + Base64Encode((const uint8_t *)compressed.data(), compressed.size());
}

bool ParseCode(const std::string &input, char *kind, uint32_t *nonce, int *slot, std::string *sdp) {
	std::string code;
	for (char c : input) {
		if (!isspace((unsigned char)c))
			code.push_back(c);
	}
	size_t start = code.find(kCodePrefix);
	if (start == std::string::npos || code.size() > kMaxCodeLength)
		return false;
	code = code.substr(start + strlen(kCodePrefix));
	std::vector<uint8_t> bytes = Base64Decode(code.data(), code.size());
	if (bytes.empty())
		return false;
	std::string plain;
	if (!decompress_string(std::string((const char *)bytes.data(), bytes.size()), &plain, 64 * 1024))
		return false;
	// kind \n nonce \n slot \n sdp
	size_t a = plain.find('\n');
	size_t b = a == std::string::npos ? a : plain.find('\n', a + 1);
	size_t c = b == std::string::npos ? b : plain.find('\n', b + 1);
	if (c == std::string::npos || a != 1)
		return false;
	*kind = plain[0];
	*nonce = (uint32_t)strtoul(plain.substr(a + 1, b - a - 1).c_str(), nullptr, 16);
	*slot = atoi(plain.substr(b + 1, c - b - 1).c_str());
	*sdp = plain.substr(c + 1);
	return (*kind == 'O' || *kind == 'A') && sdp->find("a=ice-ufrag:") != std::string::npos && *slot >= 1 && *slot <= kMaxClients;
}

#if PPSSPP_P2P_TUNNEL

// The ports of the host's built-in servers: SERVER_PORT (proAdhoc.h) and AEMU_POSTOFFICE_PORT
// (AdhocTransport.h), and the save sync (kSyncPort in SaveSync.cpp), which only listens while the
// host is waiting for one. None is moved by the port offset.
static const uint16_t kForwardedPorts[] = { 27312, 27313, 27314 };
static const int kNumForwardedPorts = 3;

static const char *const kDefaultStunServers[] = { "stun.l.google.com:19302", "stun.cloudflare.com:3478" };

static std::string VirtualIPForSlot(int slot) {
	// Slot 0 is the host, 1 and up the clients.
	return StringFromFormat("10.254.0.%d", slot + 1);
}

// Each UDP datagram is one of these, then its payload.
static const char kPacketKcp = 'K';
static const char kPacketPing = 'P';
static const char kPacketPong = 'Q';
// KCP messages: a type, the stream id (little endian), then the payload.
enum : uint8_t {
	MSG_OPEN = 1,   // payload: index into kForwardedPorts
	MSG_DATA = 2,
	MSG_CLOSE = 3,  // The sender is done sending on this stream (a FIN).
	MSG_RESET = 4,  // The stream failed or was refused: drop it at once.
	MSG_INFO = 5,   // Not a stream (id 0): the sender's info text (SetLocalInfo), whenever it changes.
};
static const int kKcpMtu = 1180;
static const size_t kTcpReadChunk = 8192;
// Stop reading from the game's sockets while KCP has this many segments waiting to go.
static const int kMaxKcpWaitSnd = 512;
// How long a client keeps re-arming checks for a host that hasn't pasted its answer yet.
static const double kClientWaitSeconds = 15 * 60.0;

static double NowSeconds() {
	using namespace std::chrono;
	return duration_cast<duration<double>>(steady_clock::now().time_since_epoch()).count();
}

static uint32_t NowMs() {
	return (uint32_t)(uint64_t)(NowSeconds() * 1000.0);
}

struct Stream {
	SOCKET fd = INVALID_SOCKET;
	bool connecting = false;     // Host: the connect to the local server is still going.
	// TCP's half-close carried over: each side's FIN is a MSG_CLOSE, and the stream ends once both
	// directions are done (a protocol may stop sending and still wait for the reply).
	bool remoteClosed = false;   // The other side is done sending: shut down ours once outBuf is written.
	bool shutdownSent = false;
	bool localEof = false;       // Our socket is done sending, and the other side's been told.
	std::string outBuf;          // From the tunnel, still to write to the socket.
};

struct Peer {
	int slot = 1;                // Virtual 10.254.0.(slot + 1). The host's own is 0.
	uint32_t nonce = 0;          // Ties an answer to its offer, and is the KCP conversation.
	juice_agent_t *agent = nullptr;
	int stunIndex = 0;
	std::string remoteSdp;
	std::string localSdp;
	std::string localCode;
	std::string iceUfrag, icePwd;  // Client: to re-arm the agent with the same answer.
	uint16_t localPort = 0;
	bool everConnected = false;
	double createdTime = 0.0;

	std::atomic<bool> gatheringDone{ false };
	std::atomic<int> juiceState{ JUICE_STATE_DISCONNECTED };

	std::mutex inboxMutex;
	std::deque<std::string> inbox;

	ikcpcb *kcp = nullptr;
	std::map<uint32_t, Stream> streams;
	uint32_t nextStreamId = 1;

	State state = State::Gathering;
	std::string error;
	int pingMs = -1;
	double lastPingSent = 0.0;
	bool remove = false;
	std::string sentInfo;        // The info text this peer has from us.
	bool infoSent = false;
	std::string remoteInfo;      // The peer's.

	bool Up() const {
		int s = juiceState.load();
		return s == JUICE_STATE_CONNECTED || s == JUICE_STATE_COMPLETED;
	}
};

enum class CommandType {
	MakeOffer,
	ApplyRemote,
	Disconnect,
};

struct Command {
	CommandType type;
	char kind = 0;       // 'O' offer, 'A' answer
	uint32_t nonce = 0;
	int slot = 0;
	std::string sdp;
};

static std::mutex g_mutex;
// With no peers, the tunnel thread sleeps on this until a command comes (or it's stopped).
static std::condition_variable g_idleCond;
static std::thread g_thread;
static std::atomic<bool> g_running{ false };
static std::deque<Command> g_commands;
static std::vector<std::unique_ptr<Peer>> g_peers;
static std::string g_lastCode;
static std::string g_codeToCopy;
static std::string g_globalError;
// Copies of the settings, taken on the UI thread (which may be editing them), for the tunnel thread.
static std::string g_stunConfig;
static std::string g_turnConfig;
static Role g_activeRole = Role::Host;
static SOCKET g_listeners[kNumForwardedPorts] = { INVALID_SOCKET, INVALID_SOCKET, INVALID_SOCKET };
static bool g_networkLocksHeld = false;
static std::mt19937 g_random{ std::random_device{}() };
static std::string g_localInfo;

// Shared by every peer, wherever it's sent from.
static void JuiceLog(juice_log_level_t level, const char *message) {
	if (level >= JUICE_LOG_LEVEL_WARN) {
		WARN_LOG(Log::sceNet, "P2PTunnel/juice: %s", message);
	} else {
		DEBUG_LOG(Log::sceNet, "P2PTunnel/juice: %s", message);
	}
}

// libjuice's thread.
static void WakeTunnelThread();

static void OnJuiceState(juice_agent_t *agent, juice_state_t state, void *user) {
	Peer *peer = (Peer *)user;
	peer->juiceState = (int)state;
	INFO_LOG(Log::sceNet, "P2PTunnel: peer %d ICE state %s", peer->slot, juice_state_to_string(state));
	WakeTunnelThread();
}

static void OnJuiceGatheringDone(juice_agent_t *agent, void *user) {
	Peer *peer = (Peer *)user;
	peer->gatheringDone = true;
	WakeTunnelThread();
}

// A UDP socket on loopback that the tunnel thread waits on along with the TCP sockets. Sending it a byte
// wakes the thread at once, instead of at the end of its select timeout (which Windows rounds up to its
// ~15ms timer tick), so a packet from the peer goes on to the game without waiting.
static SOCKET g_wakeSocket = INVALID_SOCKET;
static sockaddr_in g_wakeAddr{};
static std::atomic<bool> g_wakePending{ false };

static void WakeTunnelThread() {
	if (g_wakeSocket != INVALID_SOCKET && !g_wakePending.exchange(true)) {
		sendto(g_wakeSocket, "w", 1, 0, (const sockaddr *)&g_wakeAddr, sizeof(g_wakeAddr));
	}
}

static void OnJuiceRecv(juice_agent_t *agent, const char *data, size_t size, void *user) {
	Peer *peer = (Peer *)user;
	if (size == 0)
		return;
	{
		std::lock_guard<std::mutex> guard(peer->inboxMutex);
		// A peer that's not read for a while (shouldn't happen) mustn't eat all memory.
		if (peer->inbox.size() < 8192) {
			peer->inbox.emplace_back(data, size);
		}
	}
	WakeTunnelThread();
}

static int KcpOutput(const char *buf, int len, ikcpcb *kcp, void *user) {
	Peer *peer = (Peer *)user;
	if (!peer->agent || !peer->Up())
		return 0;  // KCP sends it again later.
	char packet[2048];
	if (len + 1 > (int)sizeof(packet))
		return -1;
	packet[0] = kPacketKcp;
	memcpy(packet + 1, buf, len);
	juice_send(peer->agent, packet, len + 1);
	return 0;
}

static bool SplitHostPort(const std::string &str, uint16_t defaultPort, std::string *host, uint16_t *port) {
	std::string s(StripSpaces(str));
	if (s.empty())
		return false;
	size_t colon = s.rfind(':');
	if (colon != std::string::npos && s.find(':') == colon) {
		*host = s.substr(0, colon);
		int p = atoi(s.c_str() + colon + 1);
		*port = p > 0 && p < 65536 ? (uint16_t)p : defaultPort;
	} else {
		*host = s;
		*port = defaultPort;
	}
	return !host->empty();
}

static std::vector<std::string> StunServers() {
	std::vector<std::string> list;
	if (!StripSpaces(g_stunConfig).empty())
		list.emplace_back(StripSpaces(g_stunConfig));
	for (const char *s : kDefaultStunServers) {
		if (std::find(list.begin(), list.end(), s) == list.end())
			list.push_back(s);
	}
	return list;
}

// "user:password@host:port", with an optional "turn:" in front.
static bool ParseTurnServer(const std::string &str, std::string *host, uint16_t *port, std::string *user, std::string *password) {
	std::string s(StripSpaces(str));
	if (startsWith(s, "turn:"))
		s = s.substr(5);
	if (s.empty())
		return false;
	size_t at = s.rfind('@');
	if (at != std::string::npos) {
		std::string cred = s.substr(0, at);
		s = s.substr(at + 1);
		size_t colon = cred.find(':');
		*user = cred.substr(0, colon);
		*password = colon == std::string::npos ? "" : cred.substr(colon + 1);
	}
	return SplitHostPort(s, 3478, host, port);
}

static void DestroyAgent(Peer *peer) {
	if (peer->agent) {
		// No callbacks come after this returns.
		juice_destroy(peer->agent);
		peer->agent = nullptr;
	}
	peer->gatheringDone = false;
	peer->juiceState = JUICE_STATE_DISCONNECTED;
	std::lock_guard<std::mutex> guard(peer->inboxMutex);
	peer->inbox.clear();
}

// Makes the agent and starts gathering. If the peer's remote description is known (the client), it's set
// first, so the agent takes the controlled role. reuse keeps the ICE credentials and port, so the code
// already given out stays good.
static bool StartAgent(Peer *peer, bool reuse) {
	DestroyAgent(peer);

	std::vector<std::string> stuns = StunServers();
	std::string stunHost;
	uint16_t stunPort = 3478;
	SplitHostPort(stuns[std::min(peer->stunIndex, (int)stuns.size() - 1)], 3478, &stunHost, &stunPort);

	std::string turnHost, turnUser, turnPassword;
	uint16_t turnPort = 3478;
	juice_turn_server_t turn{};
	bool hasTurn = ParseTurnServer(g_turnConfig, &turnHost, &turnPort, &turnUser, &turnPassword);
	if (hasTurn) {
		turn.host = turnHost.c_str();
		turn.port = turnPort;
		turn.username = turnUser.c_str();
		turn.password = turnPassword.c_str();
	}

	juice_config_t config{};
	config.concurrency_mode = JUICE_CONCURRENCY_MODE_POLL;
	config.stun_server_host = stunHost.c_str();
	config.stun_server_port = stunPort;
	config.turn_servers = hasTurn ? &turn : nullptr;
	config.turn_servers_count = hasTurn ? 1 : 0;
	if (reuse && peer->localPort) {
		config.local_port_range_begin = peer->localPort;
		config.local_port_range_end = peer->localPort;
	}
	config.cb_state_changed = &OnJuiceState;
	config.cb_gathering_done = &OnJuiceGatheringDone;
	config.cb_recv = &OnJuiceRecv;
	config.user_ptr = peer;

	peer->agent = juice_create(&config);
	if (!peer->agent) {
		peer->state = State::Error;
		peer->error = "Could not create the ICE agent";
		return false;
	}
	if (reuse && !peer->iceUfrag.empty()) {
		juice_set_local_ice_attributes(peer->agent, peer->iceUfrag.c_str(), peer->icePwd.c_str());
	}
	if (!peer->remoteSdp.empty()) {
		if (juice_set_remote_description(peer->agent, peer->remoteSdp.c_str()) < 0) {
			peer->state = State::Error;
			peer->error = "Invalid connection code";
			return false;
		}
	}
	peer->state = State::Gathering;
	INFO_LOG(Log::sceNet, "P2PTunnel: peer %d gathering candidates (STUN %s:%d%s)", peer->slot, stunHost.c_str(), stunPort, hasTurn ? ", with TURN" : "");
	if (juice_gather_candidates(peer->agent) < 0) {
		peer->state = State::Error;
		peer->error = "Could not gather network candidates";
		return false;
	}
	return true;
}

static void CreateKcp(Peer *peer) {
	if (peer->kcp)
		return;
	peer->kcp = ikcp_create(peer->nonce, peer);
	peer->kcp->output = &KcpOutput;
	// Fast mode: no delay, 10ms interval, fast resend after 2 skips, no congestion window.
	ikcp_nodelay(peer->kcp, 1, 10, 2, 1);
	ikcp_wndsize(peer->kcp, 256, 256);
	ikcp_setmtu(peer->kcp, kKcpMtu);
}

static void CloseStream(Stream &stream) {
	if (stream.fd != INVALID_SOCKET) {
		shutdown(stream.fd, SD_BOTH);
		closesocket(stream.fd);
		stream.fd = INVALID_SOCKET;
	}
}

static void SendMessage(Peer *peer, uint8_t type, uint32_t id, const char *payload, size_t len) {
	if (!peer->kcp)
		return;
	std::string msg;
	msg.resize(5 + len);
	msg[0] = (char)type;
	msg[1] = (char)(id & 0xFF);
	msg[2] = (char)((id >> 8) & 0xFF);
	msg[3] = (char)((id >> 16) & 0xFF);
	msg[4] = (char)((id >> 24) & 0xFF);
	if (len)
		memcpy(&msg[5], payload, len);
	ikcp_send(peer->kcp, msg.data(), (int)msg.size());
}

static void ClosePeerStreams(Peer *peer) {
	for (auto &it : peer->streams) {
		CloseStream(it.second);
	}
	peer->streams.clear();
}

static void DestroyPeer(Peer *peer) {
	ClosePeerStreams(peer);
	DestroyAgent(peer);
	if (peer->kcp) {
		ikcp_release(peer->kcp);
		peer->kcp = nullptr;
	}
}

// The tunnel thread waits with select(). Outside Windows, an fd_set only holds descriptors below
// FD_SETSIZE, and a larger one would write past it. Windows limits the count instead (see addFd).
static bool SelectableFd(SOCKET fd) {
#if PPSSPP_PLATFORM(WINDOWS)
	return fd != INVALID_SOCKET;
#else
	return fd != INVALID_SOCKET && fd < FD_SETSIZE;
#endif
}

static void SetNonBlocking(SOCKET fd) {
#if PPSSPP_PLATFORM(WINDOWS)
	u_long on = 1;
	ioctlsocket(fd, FIONBIO, &on);
#else
	int flags = fcntl(fd, F_GETFL, 0);
	fcntl(fd, F_SETFL, flags | O_NONBLOCK);
#endif
}

static void SetNoDelay(SOCKET fd) {
	int one = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
#if defined(SO_NOSIGPIPE)
	setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, (const char *)&one, sizeof(one));
#endif
}

// Host: a client opened a connection to one of our servers.
static void OpenLocalStream(Peer *peer, uint32_t id, int portIndex) {
	if (portIndex < 0 || portIndex >= kNumForwardedPorts || peer->streams.count(id)) {
		// Only the two server ports, nothing else on this machine.
		SendMessage(peer, MSG_RESET, id, nullptr, 0);
		return;
	}
	SOCKET fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (!SelectableFd(fd)) {
		if (fd != INVALID_SOCKET)
			closesocket(fd);
		SendMessage(peer, MSG_RESET, id, nullptr, 0);
		return;
	}
	SetNonBlocking(fd);
	SetNoDelay(fd);

	// Come from the client's own loopback address, so the ad hoc server sees one address per player.
	sockaddr_in src{};
	src.sin_family = AF_INET;
	src.sin_addr.s_addr = htonl(0x7FFE0000 | (uint32_t)(peer->slot + 1));  // 127.254.0.(slot+1)
	src.sin_port = 0;
	if (bind(fd, (sockaddr *)&src, sizeof(src)) == SOCKET_ERROR) {
		// Not every OS has the whole 127/8 (macOS). Then everyone shares 127.0.0.1, which the relay copes with.
		DEBUG_LOG(Log::sceNet, "P2PTunnel: couldn't bind to the loopback alias for peer %d", peer->slot);
	}

	sockaddr_in dst{};
	dst.sin_family = AF_INET;
	dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	dst.sin_port = htons(kForwardedPorts[portIndex]);
	Stream stream;
	stream.fd = fd;
	if (connect(fd, (sockaddr *)&dst, sizeof(dst)) == SOCKET_ERROR) {
		int err = socket_errno;
		if (!connectInProgress(err)) {
			WARN_LOG(Log::sceNet, "P2PTunnel: connecting to local port %d failed (%d)", kForwardedPorts[portIndex], err);
			closesocket(fd);
			SendMessage(peer, MSG_RESET, id, nullptr, 0);
			return;
		}
		stream.connecting = true;
	}
	peer->streams[id] = std::move(stream);
	DEBUG_LOG(Log::sceNet, "P2PTunnel: peer %d stream %u -> local port %d", peer->slot, id, kForwardedPorts[portIndex]);
}

static void HandleMessage(Peer *peer, const char *data, int len) {
	if (len < 5)
		return;
	uint8_t type = (uint8_t)data[0];
	uint32_t id = (uint8_t)data[1] | ((uint8_t)data[2] << 8) | ((uint8_t)data[3] << 16) | ((uint32_t)(uint8_t)data[4] << 24);
	const char *payload = data + 5;
	int payloadLen = len - 5;

	switch (type) {
	case MSG_OPEN:
		if (g_activeRole == Role::Host && payloadLen >= 1) {
			OpenLocalStream(peer, id, (uint8_t)payload[0]);
		}
		break;
	case MSG_DATA:
	{
		auto it = peer->streams.find(id);
		if (it != peer->streams.end() && !it->second.remoteClosed) {
			it->second.outBuf.append(payload, payloadLen);
		}
		break;
	}
	case MSG_CLOSE:
	{
		auto it = peer->streams.find(id);
		if (it != peer->streams.end()) {
			it->second.remoteClosed = true;
		}
		break;
	}
	case MSG_RESET:
	{
		auto it = peer->streams.find(id);
		if (it != peer->streams.end()) {
			CloseStream(it->second);
			peer->streams.erase(it);
		}
		break;
	}
	case MSG_INFO:
		if (payloadLen <= 4096) {
			peer->remoteInfo.assign(payload, payloadLen);
		}
		break;
	}
}

static std::string SdpAttribute(const std::string &sdp, const char *name) {
	size_t pos = sdp.find(name);
	if (pos == std::string::npos)
		return "";
	pos += strlen(name);
	size_t end = sdp.find_first_of("\r\n", pos);
	return sdp.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
}

// The port of the first host candidate: libjuice uses one UDP socket for all of them.
static uint16_t SdpHostPort(const std::string &sdp) {
	size_t pos = 0;
	while ((pos = sdp.find("a=candidate:", pos)) != std::string::npos) {
		size_t end = sdp.find_first_of("\r\n", pos);
		std::string line = sdp.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
		pos += 12;
		if (line.find(" UDP ") == std::string::npos && line.find(" udp ") == std::string::npos)
			continue;
		if (line.find(" typ host") == std::string::npos)
			continue;
		std::vector<std::string> parts;
		SplitString(line, ' ', parts);
		// candidate:foundation component transport priority address port typ host
		if (parts.size() >= 6)
			return (uint16_t)atoi(parts[5].c_str());
	}
	return 0;
}

static void SetNetworkLocks(bool on) {
	if (on != g_networkLocksHeld) {
		g_networkLocksHeld = on;
		// On Android, keeps the Wi-Fi up at low latency and lets broadcasts in while we play.
		System_SetNetworkLowLatencyLock(on);
	}
}

static void CloseListeners();

static bool OpenListeners(std::string *error) {
	for (int i = 0; i < kNumForwardedPorts; i++) {
		if (g_listeners[i] != INVALID_SOCKET)
			continue;
		SOCKET fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (!SelectableFd(fd)) {
			if (fd != INVALID_SOCKET)
				closesocket(fd);
			CloseListeners();
			*error = "Could not create a socket";
			return false;
		}
		int one = 1;
		setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof(one));
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		addr.sin_port = htons(kForwardedPorts[i]);
		if (bind(fd, (sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR || listen(fd, 8) == SOCKET_ERROR) {
			closesocket(fd);
			// Don't leave the first one taken.
			CloseListeners();
			*error = StringFromFormat("Port %d is in use (is the built-in ad hoc server on?)", kForwardedPorts[i]);
			return false;
		}
		SetNonBlocking(fd);
		g_listeners[i] = fd;
	}
	return true;
}

static void CloseListeners() {
	for (auto &fd : g_listeners) {
		if (fd != INVALID_SOCKET) {
			closesocket(fd);
			fd = INVALID_SOCKET;
		}
	}
}

static void DropAllPeers() {
	for (auto &peer : g_peers) {
		DestroyPeer(peer.get());
	}
	g_peers.clear();
	CloseListeners();
	SetNetworkLocks(false);
}

static Peer *FindPeerByNonce(uint32_t nonce) {
	for (auto &peer : g_peers) {
		if (peer->nonce == nonce && !peer->remove)
			return peer.get();
	}
	return nullptr;
}

static void RunCommand(const Command &cmd) {
	switch (cmd.type) {
	case CommandType::Disconnect:
		DropAllPeers();
		g_lastCode.clear();
		g_globalError.clear();
		break;

	case CommandType::MakeOffer:
	{
		if (g_activeRole != Role::Host) {
			// Switched roles: start over.
			DropAllPeers();
			g_activeRole = Role::Host;
		}
		// Reuse an offer nobody's answered, rather than piling them up. One still being made gets copied
		// when it's ready.
		for (auto &peer : g_peers) {
			if (!peer->everConnected && peer->remoteSdp.empty() && peer->state != State::Error) {
				if (!peer->localCode.empty()) {
					g_lastCode = peer->localCode;
					g_codeToCopy = peer->localCode;
				}
				return;
			}
		}
		// Free a slot from a client that's gone, then take the lowest free one.
		g_peers.erase(std::remove_if(g_peers.begin(), g_peers.end(), [](const std::unique_ptr<Peer> &p) {
			if (p->state == State::Error && !p->Up()) {
				DestroyPeer(p.get());
				return true;
			}
			return false;
		}), g_peers.end());
		int slot = 1;
		for (; slot <= kMaxClients; slot++) {
			bool used = false;
			for (auto &peer : g_peers)
				used = used || peer->slot == slot;
			if (!used)
				break;
		}
		if (slot > kMaxClients) {
			g_globalError = "The room is full";
			return;
		}
		auto peer = std::make_unique<Peer>();
		peer->slot = slot;
		peer->nonce = g_random();
		peer->createdTime = NowSeconds();
		g_globalError.clear();
		StartAgent(peer.get(), false);
		g_peers.push_back(std::move(peer));
		SetNetworkLocks(true);
		break;
	}

	case CommandType::ApplyRemote:
	{
		if (cmd.kind == 'O') {
			// We're a client, and this is the host's offer. One host at a time: start over.
			DropAllPeers();
			g_activeRole = Role::Client;
			g_lastCode.clear();
			std::string error;
			if (!OpenListeners(&error)) {
				g_globalError = error;
				return;
			}
			auto peer = std::make_unique<Peer>();
			peer->slot = cmd.slot;
			peer->nonce = cmd.nonce;
			peer->remoteSdp = cmd.sdp;
			peer->createdTime = NowSeconds();
			g_globalError.clear();
			StartAgent(peer.get(), false);
			g_peers.push_back(std::move(peer));
			SetNetworkLocks(true);
		} else {
			// We're the host, and this is a client's answer to one of our offers.
			Peer *peer = FindPeerByNonce(cmd.nonce);
			if (!peer || g_activeRole != Role::Host || !peer->agent) {
				g_globalError = "This code answers an offer that's no longer open. Make a new code.";
				return;
			}
			if (!peer->remoteSdp.empty()) {
				// Pasted twice.
				return;
			}
			peer->remoteSdp = cmd.sdp;
			if (juice_set_remote_description(peer->agent, cmd.sdp.c_str()) < 0) {
				peer->state = State::Error;
				peer->error = "Invalid connection code";
				return;
			}
			juice_set_remote_gathering_done(peer->agent);
			peer->state = State::Connecting;
			g_globalError.clear();
		}
		break;
	}
	}
}

// Called with g_mutex held. Moves a peer along through gathering, connecting and connected.
static void UpdatePeerState(Peer *peer) {
	if (!peer->agent)
		return;

	if (peer->gatheringDone && peer->localCode.empty() && peer->state != State::Error) {
		char sdp[JUICE_MAX_SDP_STRING_LEN];
		if (juice_get_local_description(peer->agent, sdp, sizeof(sdp)) < 0) {
			peer->state = State::Error;
			peer->error = "Could not describe the local connection";
			return;
		}
		std::string local(sdp);
		bool hasPublic = local.find("typ srflx") != std::string::npos || local.find("typ relay") != std::string::npos;
		if (!hasPublic && peer->stunIndex + 1 < (int)StunServers().size()) {
			// That STUN server didn't answer: try the next.
			peer->stunIndex++;
			WARN_LOG(Log::sceNet, "P2PTunnel: no public address found, trying the next STUN server");
			StartAgent(peer, false);
			return;
		}
		if (!hasPublic) {
			WARN_LOG(Log::sceNet, "P2PTunnel: no STUN server answered, only local addresses can be reached");
		}
		peer->localSdp = local;
		peer->iceUfrag = SdpAttribute(local, "a=ice-ufrag:");
		peer->icePwd = SdpAttribute(local, "a=ice-pwd:");
		peer->localPort = SdpHostPort(local);
		bool isHost = g_activeRole == Role::Host;
		peer->localCode = MakeCode(isHost ? 'O' : 'A', peer->nonce, peer->slot, local);
		g_lastCode = peer->localCode;
		g_codeToCopy = peer->localCode;
		peer->state = isHost ? State::WaitingForPeer : State::Connecting;
		if (!isHost) {
			juice_set_remote_gathering_done(peer->agent);
		}
	}

	int js = peer->juiceState.load();
	if (peer->Up()) {
		if (!peer->everConnected || (peer->state != State::ConnectedDirect && peer->state != State::ConnectedRelay)) {
			char local[JUICE_MAX_CANDIDATE_SDP_STRING_LEN] = {}, remote[JUICE_MAX_CANDIDATE_SDP_STRING_LEN] = {};
			bool relayed = false;
			if (juice_get_selected_candidates(peer->agent, local, sizeof(local), remote, sizeof(remote)) == 0) {
				relayed = strstr(local, "typ relay") || strstr(remote, "typ relay");
				INFO_LOG(Log::sceNet, "P2PTunnel: peer %d connected (%s <-> %s)", peer->slot, local, remote);
			}
			peer->state = relayed ? State::ConnectedRelay : State::ConnectedDirect;
			peer->everConnected = true;
			peer->error.clear();
			CreateKcp(peer);
			// A new KCP conversation: the peer has nothing from us yet.
			peer->infoSent = false;
			peer->remoteInfo.clear();
		}
	} else if (js == JUICE_STATE_FAILED) {
		if (g_activeRole == Role::Client && !peer->everConnected && !peer->localCode.empty() &&
			NowSeconds() - peer->createdTime < kClientWaitSeconds) {
			// The host hasn't pasted our answer yet, and our checks ran out. Check again, as the same
			// endpoint, so the answer we gave stays good.
			INFO_LOG(Log::sceNet, "P2PTunnel: no answer from the host yet, checking again");
			std::string code = peer->localCode;
			StartAgent(peer, true);
			peer->localCode = code;
			peer->state = State::Connecting;
			// The code's already made, so skip making it again when gathering ends.
			return;
		}
		if (peer->state != State::Error) {
			peer->state = State::Error;
			peer->error = peer->everConnected ? "Connection lost" : "Could not connect to the partner";
			WARN_LOG(Log::sceNet, "P2PTunnel: peer %d: %s", peer->slot, peer->error.c_str());
		}
		ClosePeerStreams(peer);
		if (peer->kcp) {
			ikcp_release(peer->kcp);
			peer->kcp = nullptr;
		}
		peer->remoteInfo.clear();
	}
}

static void PumpPeer(Peer *peer, uint32_t nowMs) {
	std::deque<std::string> packets;
	{
		std::lock_guard<std::mutex> guard(peer->inboxMutex);
		packets.swap(peer->inbox);
	}
	for (const std::string &p : packets) {
		switch (p[0]) {
		case kPacketKcp:
			if (peer->kcp)
				ikcp_input(peer->kcp, p.data() + 1, (long)p.size() - 1);
			break;
		case kPacketPing:
			if (peer->agent && p.size() == 9) {
				std::string pong = p;
				pong[0] = kPacketPong;
				juice_send(peer->agent, pong.data(), pong.size());
			}
			break;
		case kPacketPong:
			if (p.size() == 9) {
				double sent;
				memcpy(&sent, p.data() + 1, sizeof(sent));
				int rtt = (int)((NowSeconds() - sent) * 1000.0 + 0.5);
				if (rtt >= 0 && rtt < 60000)
					peer->pingMs = peer->pingMs < 0 ? rtt : (peer->pingMs * 3 + rtt) / 4;
			}
			break;
		}
	}

	if (!peer->kcp)
		return;

	if (peer->Up() && NowSeconds() - peer->lastPingSent >= 1.0) {
		peer->lastPingSent = NowSeconds();
		char ping[9];
		ping[0] = kPacketPing;
		memcpy(ping + 1, &peer->lastPingSent, sizeof(double));
		juice_send(peer->agent, ping, sizeof(ping));
	}

	ikcp_update(peer->kcp, nowMs);
	std::vector<char> buf;
	int size;
	while ((size = ikcp_peeksize(peer->kcp)) > 0) {
		buf.resize(size);
		if (ikcp_recv(peer->kcp, buf.data(), size) < 0)
			break;
		HandleMessage(peer, buf.data(), size);
	}
}

// Reads what's waiting on a stream's socket into the tunnel. False if the socket's broken.
static bool ReadStream(Peer *peer, uint32_t id, Stream &stream) {
	char buf[kTcpReadChunk];
	int n = (int)recv(stream.fd, buf, sizeof(buf), 0);
	if (n > 0) {
		SendMessage(peer, MSG_DATA, id, buf, n);
		return true;
	}
	if (n == 0) {
		// Done sending, though it may still be reading: pass the FIN on.
		stream.localEof = true;
		SendMessage(peer, MSG_CLOSE, id, nullptr, 0);
		return true;
	}
	return connectInProgress(socket_errno);
}

// Writes what it can of the stream's buffer. False if the socket's broken.
static bool WriteStream(Stream &stream) {
	while (!stream.outBuf.empty()) {
		int n = (int)send(stream.fd, stream.outBuf.data(), (int)std::min(stream.outBuf.size(), (size_t)65536), MSG_NOSIGNAL);
		if (n > 0) {
			stream.outBuf.erase(0, n);
		} else if (n < 0 && connectInProgress(socket_errno)) {
			return true;
		} else {
			return false;
		}
	}
	return true;
}

static void TunnelThread() {
	SetCurrentThreadName("P2PTunnel");
	INFO_LOG(Log::sceNet, "P2PTunnel: thread started");

	{
		std::lock_guard<std::mutex> guard(g_mutex);
		SOCKET fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		socklen_t len = sizeof(addr);
		if (SelectableFd(fd) && bind(fd,(sockaddr *)&addr, sizeof(addr)) == 0 && getsockname(fd, (sockaddr *)&addr, &len) == 0) {
			SetNonBlocking(fd);
			g_wakeAddr = addr;
			g_wakeSocket = fd;
		} else if (fd != INVALID_SOCKET) {
			// Still works, just with up to a timer tick more latency.
			WARN_LOG(Log::sceNet, "P2PTunnel: couldn't make the wake socket");
			closesocket(fd);
		}
	}

	while (g_running) {
		{
			// Nothing to do between sessions (after a disconnect, or before the first code).
			std::unique_lock<std::mutex> lock(g_mutex);
			g_idleCond.wait(lock, [] {
				return !g_running || !g_commands.empty() || !g_peers.empty();
			});
		}
		if (!g_running)
			break;

		// Windows reports a failed connect in the except set, not the write set.
		fd_set readSet, writeSet, exceptSet;
		FD_ZERO(&readSet);
		FD_ZERO(&writeSet);
		FD_ZERO(&exceptSet);
		SOCKET maxFd = 0;
		int fdCount = 0;
		auto addFd = [&](SOCKET fd, fd_set *set) {
			if (fdCount >= FD_SETSIZE - 1)
				return;
			FD_SET(fd, set);
			fdCount++;
			if (fd > maxFd)
				maxFd = fd;
		};

		{
			std::lock_guard<std::mutex> guard(g_mutex);
			while (!g_commands.empty()) {
				Command cmd = std::move(g_commands.front());
				g_commands.pop_front();
				RunCommand(cmd);
			}

			uint32_t nowMs = NowMs();
			for (auto &peer : g_peers) {
				UpdatePeerState(peer.get());
				if (peer->kcp && (!peer->infoSent || peer->sentInfo != g_localInfo)) {
					SendMessage(peer.get(), MSG_INFO, 0, g_localInfo.data(), g_localInfo.size());
					peer->sentInfo = g_localInfo;
					peer->infoSent = true;
				}
				PumpPeer(peer.get(), nowMs);

				// Finish the streams that are done.
				for (auto it = peer->streams.begin(); it != peer->streams.end();) {
					Stream &s = it->second;
					if (s.remoteClosed && s.outBuf.empty() && !s.shutdownSent && !s.connecting) {
						shutdown(s.fd, SD_SEND);
						s.shutdownSent = true;
					}
					if (s.remoteClosed && s.localEof && s.outBuf.empty()) {
						CloseStream(s);
						it = peer->streams.erase(it);
					} else {
						++it;
					}
				}

				bool canRead = peer->kcp && ikcp_waitsnd(peer->kcp) < kMaxKcpWaitSnd;
				for (auto &it : peer->streams) {
					Stream &s = it.second;
					if (s.connecting || !s.outBuf.empty())
						addFd(s.fd, &writeSet);
					if (s.connecting)
						addFd(s.fd, &exceptSet);
					if (!s.connecting && canRead && !s.localEof)
						addFd(s.fd, &readSet);
				}
			}
			for (SOCKET fd : g_listeners) {
				if (fd != INVALID_SOCKET)
					addFd(fd, &readSet);
			}
			if (g_wakeSocket != INVALID_SOCKET)
				addFd(g_wakeSocket, &readSet);
		}

		// Packets from the peers and commands wake it through the wake socket at once, so this only
		// bounds how late KCP's timers (resends) run.
		timeval tv{ 0, 10000 };
		if (fdCount > 0) {
			select((int)maxFd + 1, &readSet, &writeSet, &exceptSet, &tv);
		} else {
			sleep_ms(10, "p2p-tunnel-idle");
		}

		std::lock_guard<std::mutex> guard(g_mutex);
		if (fdCount == 0)
			continue;

		if (g_wakeSocket != INVALID_SOCKET && FD_ISSET(g_wakeSocket, &readSet)) {
			// Clear the flag first, so a wake that comes in while draining isn't lost.
			g_wakePending = false;
			char drain[64];
			while (recv(g_wakeSocket, drain, sizeof(drain), 0) > 0) {
			}
		}

		// Client: the game connected to one of our listeners. Open the same on the host.
		for (int i = 0; i < kNumForwardedPorts; i++) {
			SOCKET lfd = g_listeners[i];
			if (lfd == INVALID_SOCKET || !FD_ISSET(lfd, &readSet))
				continue;
			sockaddr_in from{};
			socklen_t fromLen = sizeof(from);
			SOCKET fd = accept(lfd, (sockaddr *)&from, &fromLen);
			if (fd == INVALID_SOCKET)
				continue;
			if (!SelectableFd(fd)) {
				WARN_LOG(Log::sceNet, "P2PTunnel: socket number %d too high for select", (int)fd);
				closesocket(fd);
				continue;
			}
			Peer *host = g_peers.empty() ? nullptr : g_peers[0].get();
			if (!host || !host->kcp || !host->Up()) {
				// Not connected yet. The game tries again.
				closesocket(fd);
				continue;
			}
			SetNonBlocking(fd);
			SetNoDelay(fd);
			uint32_t id = host->nextStreamId++;
			Stream stream;
			stream.fd = fd;
			host->streams[id] = std::move(stream);
			char portIndex = (char)i;
			SendMessage(host, MSG_OPEN, id, &portIndex, 1);
			DEBUG_LOG(Log::sceNet, "P2PTunnel: stream %u opened to host port %d", id, kForwardedPorts[i]);
		}

		for (auto &peer : g_peers) {
			for (auto it = peer->streams.begin(); it != peer->streams.end();) {
				uint32_t id = it->first;
				Stream &s = it->second;
				bool ok = true;
				if (s.fd == INVALID_SOCKET) {
					ok = false;
				} else if (s.connecting && FD_ISSET(s.fd, &exceptSet)) {
					ok = false;
				} else if (s.connecting && FD_ISSET(s.fd, &writeSet)) {
					int err = 0;
					socklen_t len = sizeof(err);
					getsockopt(s.fd, SOL_SOCKET, SO_ERROR, (char *)&err, &len);
					if (err != 0) {
						ok = false;
					} else {
						s.connecting = false;
					}
				} else if (!s.connecting) {
					if (FD_ISSET(s.fd, &readSet))
						ok = ReadStream(peer.get(), id, s);
					if (ok && FD_ISSET(s.fd, &writeSet))
						ok = WriteStream(s);
				}
				if (!ok) {
					SendMessage(peer.get(), MSG_RESET, id, nullptr, 0);
					CloseStream(s);
					it = peer->streams.erase(it);
				} else {
					++it;
				}
			}
			if (peer->kcp)
				ikcp_flush(peer->kcp);
		}
	}

	{
		std::lock_guard<std::mutex> guard(g_mutex);
		// No agents are left after this, so no callbacks use the wake socket any more.
		DropAllPeers();
		if (g_wakeSocket != INVALID_SOCKET) {
			closesocket(g_wakeSocket);
			g_wakeSocket = INVALID_SOCKET;
		}
	}
	INFO_LOG(Log::sceNet, "P2PTunnel: thread stopped");
}

// On the UI thread, with g_mutex held, before queueing a command.
static void EnsureThread() {
	g_stunConfig = g_Config.sP2PStunServer;
	g_turnConfig = g_Config.sP2PTurnServer;
	if (g_running)
		return;
	static bool logSet = false;
	if (!logSet) {
		juice_set_log_handler(&JuiceLog);
		juice_set_log_level(JUICE_LOG_LEVEL_WARN);
		logSet = true;
	}
	if (g_thread.joinable())
		g_thread.join();
	g_running = true;
	g_thread = std::thread(&TunnelThread);
}

void GenerateLocalCode() {
	std::lock_guard<std::mutex> guard(g_mutex);
	if (GetRole() == Role::Client) {
		// The client's code is its answer, made when the host's code is pasted.
		if (!g_lastCode.empty())
			g_codeToCopy = g_lastCode;
		return;
	}
	EnsureThread();
	Command cmd{ CommandType::MakeOffer };
	g_commands.push_back(cmd);
	g_idleCond.notify_one();
}

bool SubmitRemoteCode(const std::string &code, std::string *error) {
	Command cmd{ CommandType::ApplyRemote };
	if (!ParseCode(code, &cmd.kind, &cmd.nonce, &cmd.slot, &cmd.sdp)) {
		*error = "Invalid connection code";
		return false;
	}
	Role role = GetRole();
	if (role == Role::Client && cmd.kind != 'O') {
		*error = "This is a client's code. As the client, paste the host's code.";
		return false;
	}
	if (role == Role::Host && cmd.kind != 'A') {
		*error = "This is a host's code. As the host, paste the code your partner sent back.";
		return false;
	}
	std::lock_guard<std::mutex> guard(g_mutex);
	EnsureThread();
	g_commands.push_back(std::move(cmd));
	g_idleCond.notify_one();
	return true;
}

std::string LastLocalCode() {
	std::lock_guard<std::mutex> guard(g_mutex);
	return g_lastCode;
}

std::string TakeCodeToCopy() {
	std::lock_guard<std::mutex> guard(g_mutex);
	std::string code;
	code.swap(g_codeToCopy);
	return code;
}

void Disconnect() {
	std::lock_guard<std::mutex> guard(g_mutex);
	g_codeToCopy.clear();
	if (g_running) {
		Command cmd{ CommandType::Disconnect };
		g_commands.push_back(cmd);
		g_idleCond.notify_one();
	} else {
		g_lastCode.clear();
		g_globalError.clear();
	}
}

void Shutdown() {
	{
		// Under the lock, so the thread can't miss it between checking and starting to wait.
		std::lock_guard<std::mutex> guard(g_mutex);
		g_running = false;
	}
	g_idleCond.notify_all();
	if (g_thread.joinable())
		g_thread.join();
	std::lock_guard<std::mutex> guard(g_mutex);
	g_commands.clear();
	g_lastCode.clear();
	g_codeToCopy.clear();
}

void SetLocalInfo(const std::string &info) {
	std::lock_guard<std::mutex> guard(g_mutex);
	if (g_localInfo == info)
		return;
	g_localInfo = info;
	g_idleCond.notify_one();
}

std::vector<std::string> PeerInfos() {
	std::vector<std::string> infos;
	std::lock_guard<std::mutex> guard(g_mutex);
	for (auto &peer : g_peers) {
		if (peer->kcp && (peer->state == State::ConnectedDirect || peer->state == State::ConnectedRelay))
			infos.push_back(peer->remoteInfo);
	}
	return infos;
}

static int StateRank(State s) {
	switch (s) {
	case State::ConnectedDirect: return 6;
	case State::ConnectedRelay: return 5;
	case State::Connecting: return 4;
	case State::WaitingForPeer: return 3;
	case State::Gathering: return 2;
	case State::Error: return 1;
	default: return 0;
	}
}

Status GetStatus() {
	Status status;
	std::lock_guard<std::mutex> guard(g_mutex);
	bool isHost = g_peers.empty() ? GetRole() == Role::Host : g_activeRole == Role::Host;
	status.virtualIP = isHost ? VirtualIPForSlot(0) : (g_peers.empty() ? "" : VirtualIPForSlot(g_peers[0]->slot));
	status.error = g_globalError;
	for (auto &peer : g_peers) {
		PeerInfo info;
		info.state = peer->state;
		info.virtualIP = VirtualIPForSlot(peer->slot);
		info.pingMs = peer->pingMs;
		info.streams = (int)peer->streams.size();
		status.peers.push_back(info);
		if (StateRank(info.state) > StateRank(status.state))
			status.state = info.state;
		if (info.state == State::ConnectedDirect || info.state == State::ConnectedRelay) {
			status.connectedPeers++;
			if (info.pingMs >= 0 && (status.pingMs < 0 || info.pingMs < status.pingMs))
				status.pingMs = info.pingMs;
		}
		if (status.error.empty() && info.state == State::Error && status.connectedPeers == 0)
			status.error = peer->error;
	}
	if (!status.error.empty() && status.connectedPeers == 0 && StateRank(status.state) < StateRank(State::Gathering))
		status.state = State::Error;
	return status;
}

#else  // !PPSSPP_P2P_TUNNEL

// Builds without libjuice (libretro, UWP, the Android.mk build): the setting does nothing.

void GenerateLocalCode() {}
bool SubmitRemoteCode(const std::string &code, std::string *error) {
	*error = "The P2P tunnel isn't available in this build";
	return false;
}
std::string LastLocalCode() { return ""; }
std::string TakeCodeToCopy() { return ""; }
void Disconnect() {}
void Shutdown() {}
Status GetStatus() {
	Status status;
	status.error = "The P2P tunnel isn't available in this build";
	return status;
}
void SetLocalInfo(const std::string &info) {}
std::vector<std::string> PeerInfos() { return {}; }

#endif

}  // namespace P2PTunnel
