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

// See P2PTunnel.h for what this does. The networking is all in ext/iroh-ppsspp-ffi, on its own
// threads; this is the glue to the settings, the UI and the on-screen messages.

#include "ppsspp_config.h"

#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "Common/Data/Text/I18n.h"
#include "Common/Log.h"
#include "Common/StringUtils.h"
#include "Common/System/OSD.h"
#include "Common/System/Request.h"
#include "Common/TimeUtil.h"
#include "Core/Config.h"
#include "Core/HLE/P2PTunnel.h"

#if PPSSPP_IROH_P2P
#include "ext/iroh-ppsspp-ffi/include/iroh_ppsspp.h"
#ifdef _MSC_VER
// What the Rust library needs from Windows (cargo rustc -- --print native-static-libs, and the ones
// iroh loads at runtime). CMake links these through the iroh_ppsspp target too.
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "userenv.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "ntdll.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "secur32.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "dbghelp.lib")
#pragma comment(lib, "synchronization.lib")
#pragma comment(lib, "legacy_stdio_definitions.lib")
#endif
#endif

namespace P2PTunnel {

bool IsAvailable() {
#if PPSSPP_IROH_P2P
	return true;
#else
	return false;
#endif
}

bool IsEnabled() {
	return IsAvailable() && g_Config.bEnableWlan && g_Config.bEnableP2PTunnel;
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

static std::string VirtualIPForSlot(int slot) {
	return StringFromFormat("10.254.0.%d", slot + 1);
}

#if PPSSPP_IROH_P2P

static std::mutex g_mutex;
static std::string g_ticket;      // The open room's.
static std::string g_lastError;   // Shown in the status until the next session.
static bool g_copyTicket = false; // Copy the ticket when it arrives.
static bool g_lockHeld = false;   // The Android Wi-Fi lock. UI thread only.

// Connections that aren't announced yet: we wait for the first ping, so the message has the
// latency. Slot -> when it connected. UI thread only.
static std::vector<std::pair<int, double>> g_pendingAnnounce;

static void ResetSession() {
	std::lock_guard<std::mutex> guard(g_mutex);
	g_ticket.clear();
	g_lastError.clear();
	g_copyTicket = false;
}

void CreateRoom() {
	g_Config.iP2PRole = (int)Role::Host;
	IrohPpssppStatus status{};
	iroh_ppsspp_get_status(&status);
	if (status.role == IROH_PPSSPP_ROLE_HOST && status.state != IROH_PPSSPP_STATE_ERROR) {
		// Already open: copy the ticket again (or once it's ready).
		std::lock_guard<std::mutex> guard(g_mutex);
		g_copyTicket = true;
		return;
	}
	ResetSession();
	{
		std::lock_guard<std::mutex> guard(g_mutex);
		g_copyTicket = true;
	}
	INFO_LOG(Log::sceNet, "P2PTunnel: creating an iroh room");
	iroh_ppsspp_host();
}

bool LooksLikeTicket(const std::string &text) {
	return iroh_ppsspp_ticket_is_valid(text.c_str()) != 0;
}

bool JoinRoom(const std::string &text, std::string *error) {
	if (!LooksLikeTicket(text)) {
		*error = "That's not a room ticket. Copy the whole ticket the host sent.";
		return false;
	}
	g_Config.iP2PRole = (int)Role::Client;
	ResetSession();
	INFO_LOG(Log::sceNet, "P2PTunnel: joining an iroh room");
	return iroh_ppsspp_join(text.c_str()) == 0;
}

std::string CurrentTicket() {
	std::lock_guard<std::mutex> guard(g_mutex);
	return g_ticket;
}

void Disconnect() {
	iroh_ppsspp_stop();
	ResetSession();
}

void Shutdown() {
	iroh_ppsspp_stop();
	ResetSession();
	if (g_lockHeld) {
		System_SetNetworkLowLatencyLock(false);
		g_lockHeld = false;
	}
}

static std::vector<std::string> SplitTabs(const char *text) {
	std::vector<std::string> parts;
	SplitString(text, '\t', parts);
	return parts;
}

static void Announce(int slot, const IrohPpssppStatus &status) {
	auto n = GetI18NCategory(I18NCat::NETWORKING);
	for (int i = 0; i < status.peer_count; i++) {
		const IrohPpssppPeer &peer = status.peers[i];
		if (peer.slot != slot)
			continue;
		std::string_view path = peer.direct ? n->T("Direct P2P (UDP)") : n->T("via iroh relay");
		int ms = peer.ping_ms >= 0 ? peer.ping_ms : peer.rtt_ms;
		std::string who = status.role == IROH_PPSSPP_ROLE_HOST ? ApplySafeSubstitutions(n->T("Player %1 joined"), VirtualIPForSlot(slot)) : std::string(n->T("Connected to the room"));
		std::string details = ms >= 0 ? StringFromFormat("%.*s, %d ms", (int)path.size(), path.data(), ms) : std::string(path);
		g_OSD.Show(OSDType::MESSAGE_SUCCESS, who, details, 5.0f);
		return;
	}
}

void Update() {
	auto n = GetI18NCategory(I18NCat::NETWORKING);
	char text[1024];
	int32_t type = 0;
	while (iroh_ppsspp_poll_event(&type, text, sizeof(text))) {
		std::vector<std::string> parts = SplitTabs(text);
		switch (type) {
		case IROH_PPSSPP_EV_TICKET: {
			bool copy;
			{
				std::lock_guard<std::mutex> guard(g_mutex);
				g_ticket = text;
				copy = g_copyTicket;
				g_copyTicket = false;
			}
			INFO_LOG(Log::sceNet, "P2PTunnel: room open, ticket %s", text);
			if (copy) {
				System_CopyStringToClipboard(text);
				g_OSD.Show(OSDType::MESSAGE_SUCCESS, n->T("P2P room created"), n->T("The ticket was copied to the clipboard. Send it to the other players."), 6.0f, "p2p-room");
			}
			break;
		}
		case IROH_PPSSPP_EV_CONNECTED:
			INFO_LOG(Log::sceNet, "P2PTunnel: connected: %s", text);
			if (!parts.empty())
				g_pendingAnnounce.emplace_back(atoi(parts[0].c_str()), time_now_d());
			break;
		case IROH_PPSSPP_EV_DISCONNECTED: {
			INFO_LOG(Log::sceNet, "P2PTunnel: disconnected: %s", text);
			int slot = parts.empty() ? 0 : atoi(parts[0].c_str());
			if (slot > 0)
				g_OSD.Show(OSDType::MESSAGE_INFO, ApplySafeSubstitutions(n->T("Player %1 left"), VirtualIPForSlot(slot)), 4.0f);
			break;
		}
		case IROH_PPSSPP_EV_PATH:
			INFO_LOG(Log::sceNet, "P2PTunnel: path changed: %s", text);
			if (parts.size() >= 2) {
				bool direct = parts[1] == "direct";
				g_OSD.Show(OSDType::MESSAGE_INFO, n->T("P2P connection"), direct ? n->T("Direct P2P (UDP)") : n->T("via iroh relay"), 3.0f, "p2p-path");
			}
			break;
		case IROH_PPSSPP_EV_ERROR:
			WARN_LOG(Log::sceNet, "P2PTunnel: %s", text);
			{
				std::lock_guard<std::mutex> guard(g_mutex);
				g_lastError = text;
			}
			g_OSD.Show(OSDType::MESSAGE_ERROR, n->T(text), 6.0f, "p2p-error");
			break;
		default:
			break;
		}
	}

	IrohPpssppStatus status{};
	iroh_ppsspp_get_status(&status);

	// Announce each connection with its path and latency once the first ping is back (or after a
	// few seconds without).
	double now = time_now_d();
	for (size_t i = 0; i < g_pendingAnnounce.size();) {
		int slot = g_pendingAnnounce[i].first;
		bool present = false, pinged = false;
		for (int p = 0; p < status.peer_count; p++) {
			if (status.peers[p].slot == slot) {
				present = true;
				pinged = status.peers[p].ping_ms >= 0;
			}
		}
		if (!present) {
			g_pendingAnnounce.erase(g_pendingAnnounce.begin() + i);
		} else if (pinged || now - g_pendingAnnounce[i].second > 4.0) {
			Announce(slot, status);
			g_pendingAnnounce.erase(g_pendingAnnounce.begin() + i);
		} else {
			i++;
		}
	}

	// Keep Wi-Fi awake and at low latency while a session is on (Android; nothing elsewhere).
	bool active = status.state != IROH_PPSSPP_STATE_IDLE && status.state != IROH_PPSSPP_STATE_ERROR;
	if (active != g_lockHeld) {
		System_SetNetworkLowLatencyLock(active);
		g_lockHeld = active;
	}
}

Status GetStatus() {
	Status out;
	IrohPpssppStatus status{};
	iroh_ppsspp_get_status(&status);
	bool anyDirect = false;
	for (int i = 0; i < status.peer_count; i++) {
		const IrohPpssppPeer &peer = status.peers[i];
		PeerInfo info;
		info.state = peer.direct ? State::ConnectedDirect : State::ConnectedRelay;
		info.direct = peer.direct != 0;
		info.virtualIP = VirtualIPForSlot(peer.slot);
		info.pingMs = peer.ping_ms >= 0 ? peer.ping_ms : peer.rtt_ms;
		anyDirect = anyDirect || info.direct;
		if (info.pingMs >= 0 && (out.pingMs < 0 || info.pingMs < out.pingMs))
			out.pingMs = info.pingMs;
		out.peers.push_back(info);
	}
	out.connectedPeers = (int)out.peers.size();
	switch (status.state) {
	case IROH_PPSSPP_STATE_STARTING: out.state = State::Gathering; break;
	case IROH_PPSSPP_STATE_WAITING: out.state = State::WaitingForPeer; break;
	case IROH_PPSSPP_STATE_CONNECTING: out.state = State::Connecting; break;
	case IROH_PPSSPP_STATE_CONNECTED: out.state = anyDirect ? State::ConnectedDirect : State::ConnectedRelay; break;
	case IROH_PPSSPP_STATE_ERROR: out.state = State::Error; break;
	default: out.state = State::Disconnected; break;
	}
	if (status.role == IROH_PPSSPP_ROLE_HOST)
		out.virtualIP = VirtualIPForSlot(0);
	else if (status.my_slot > 0)
		out.virtualIP = VirtualIPForSlot(status.my_slot);
	std::lock_guard<std::mutex> guard(g_mutex);
	out.error = g_lastError;
	return out;
}

void SetLocalInfo(const std::string &info) {
	iroh_ppsspp_set_local_info(info.c_str());
}

std::vector<std::string> PeerInfos() {
	std::vector<std::string> infos;
	IrohPpssppStatus status{};
	iroh_ppsspp_get_status(&status);
	char buf[1024];
	for (int i = 0; i < status.peer_count; i++) {
		if (iroh_ppsspp_peer_info(i, buf, sizeof(buf)) >= 0)
			infos.push_back(buf);
	}
	return infos;
}

#else  // !PPSSPP_IROH_P2P

// Builds without the iroh library (libretro, UWP, the Android.mk build): the tunnel is off.

static const char *kUnavailable = "The P2P tunnel isn't available in this build";

void CreateRoom() {}
bool JoinRoom(const std::string &text, std::string *error) {
	*error = kUnavailable;
	return false;
}
bool LooksLikeTicket(const std::string &text) { return false; }
std::string CurrentTicket() { return ""; }
void Disconnect() {}
void Shutdown() {}
void Update() {}
Status GetStatus() {
	Status status;
	status.error = kUnavailable;
	return status;
}
void SetLocalInfo(const std::string &info) {}
std::vector<std::string> PeerInfos() { return {}; }

#endif

}  // namespace P2PTunnel
