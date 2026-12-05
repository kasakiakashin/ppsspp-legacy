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

#pragma once

// Native P2P tunnel for ad hoc play, without a VPN or forwarded ports.
//
// The players connect directly over UDP, using ICE (libjuice) to get through NATs and CGNAT: STUN finds
// each side's public address, and an optional TURN server relays when no direct path exists. They
// exchange connection codes (the ICE descriptions, zlib-compressed and in Base64) by copy and paste:
// the host makes a code, the client pastes it and makes an answer, and the host pastes the answer.
//
// Over that path, the tunnel carries the two TCP connections ad hoc play needs to the host's built-in
// servers: the ad hoc (adhocctl) server on SERVER_PORT and the aemu_postoffice packet relay on
// AEMU_POSTOFFICE_PORT. KCP makes the UDP path reliable and ordered. With the tunnel on, everybody's
// PPSSPP uses relay mode against 127.0.0.1: the host's reaches its own servers directly, a client's
// reaches local listeners that forward to the host. The relay routes the PSP's PDP/PTP traffic by MAC,
// so the games see the usual ad hoc network, and nothing in sceNetAdhoc changes.
//
// Each player gets a virtual address: 10.254.0.1 for the host, 10.254.0.2 and up for the clients. On
// the host, a client's connections come from the loopback alias 127.254.0.N for its virtual
// 10.254.0.N, so the ad hoc server tells the players apart.
//
// When the tunnel is off, none of this runs and ad hoc networking works as it always has.

#include <cstdint>
#include <string>
#include <vector>

namespace P2PTunnel {

enum class Role {
	Host = 0,
	Client = 1,
};

enum class State {
	Disconnected,
	Gathering,       // Finding our public address (STUN).
	WaitingForPeer,  // Our code is ready, waiting for the partner's.
	Connecting,      // Both codes are in, ICE is checking paths.
	ConnectedDirect,
	ConnectedRelay,  // Through a TURN server.
	Error,
};

struct PeerInfo {
	State state = State::Disconnected;
	std::string virtualIP;
	int pingMs = -1;
	int streams = 0;
};

struct Status {
	// The best state among the peers (the client has just the host).
	State state = State::Disconnected;
	// The lowest ping among the connected peers, or -1.
	int pingMs = -1;
	int connectedPeers = 0;
	std::string virtualIP;  // Ours.
	std::string error;
	std::vector<PeerInfo> peers;
};

// Whether the tunnel is turned on in the settings (and networking is). The ad hoc code checks this at
// the points where it then behaves differently.
bool IsEnabled();
Role GetRole();

// The ad hoc server to use: 127.0.0.1 while the tunnel is enabled, the configured one otherwise.
std::string EffectiveAdhocServer();
// Whether this PPSSPP should run the built-in ad hoc server and relay.
bool ShouldRunBuiltInServer();
// The port offset to use: at least 10000 while the tunnel is enabled (Android can't bind below 1024).
int EffectivePortOffset();

// Host: starts a new connection for one more client and makes its code. Client: does nothing, the
// client's code comes from SubmitRemoteCode. The code is ready when TakeCodeToCopy returns it.
void GenerateLocalCode();
// The partner's code. On the client, the host's code (starts our answer); on the host, a client's
// answer (starts connecting). Returns false with a message if it's not a valid code.
bool SubmitRemoteCode(const std::string &code, std::string *error);
// The most recently made code. Repeats the last one if nothing new was made.
std::string LastLocalCode();
// A code that's become ready since the last call, to put on the clipboard. Empty if none.
std::string TakeCodeToCopy();

// Closes every connection.
void Disconnect();
// Stops the tunnel's thread and everything else. At shutdown.
void Shutdown();

Status GetStatus();

// A short text this device tells its connected peers: sent when a peer connects and again whenever it
// changes. The 60 FPS patch uses it (Core/FpsPatch.h), so the players can match.
void SetLocalInfo(const std::string &info);
// What each connected peer last told us (empty if nothing yet). The client has just the host's.
std::vector<std::string> PeerInfos();

// The connection code format, public for the unit tests. kind is 'O' (the host's offer) or 'A' (a
// client's answer), slot the client's (1 and up). ParseCode returns false for anything that isn't a
// valid code, and takes one pasted with extra text or line breaks around or inside it.
std::string MakeCode(char kind, uint32_t nonce, int slot, const std::string &sdp);
bool ParseCode(const std::string &input, char *kind, uint32_t *nonce, int *slot, std::string *sdp);

}  // namespace P2PTunnel
