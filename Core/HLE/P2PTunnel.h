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

// Native P2P tunnel for ad hoc play over the internet, without a VPN or forwarded ports, on iroh
// (ext/iroh-ppsspp-ffi, a static Rust library).
//
// The host creates a room and gets a ticket, which it sends to the other players however it likes.
// A client pastes the ticket and joins. iroh connects them directly over UDP when hole punching
// works (most NATs, CGNAT included), and through its public relays when it doesn't, encrypted end to
// end either way (QUIC).
//
// Over those connections the tunnel carries the TCP connections ad hoc play needs to the host's
// built-in servers: the ad hoc (adhocctl) server on SERVER_PORT, the aemu_postoffice packet relay on
// AEMU_POSTOFFICE_PORT and save sync (Core/SaveSync.h). With the tunnel on, everybody's PPSSPP uses
// relay mode against 127.0.0.1: the host's reaches its own servers directly, a client's reaches local
// listeners that forward to the host. The adhocctl server runs the groups and the room discovery, and
// the relay routes the PSP's PDP/PTP packets by MAC, broadcasts included, to every player, so the
// games see the usual ad hoc network and nothing in sceNetAdhoc changes. The host is the hub of the
// star: any number of clients can join one room.
//
// Each player gets a virtual address: 10.254.0.1 for the host, 10.254.0.2 and up for the clients. On
// the host, a client's connections come from the loopback alias 127.254.0.N for its virtual
// 10.254.0.N, so the ad hoc server tells the players apart.
//
// When the tunnel is off, none of this runs and ad hoc networking works as it always has.

#include <string>
#include <vector>

namespace P2PTunnel {

enum class Role {
	Host = 0,
	Client = 1,
};

enum class State {
	Disconnected,
	Gathering,       // Host: starting up and reaching an iroh relay.
	WaitingForPeer,  // Host: the room is open, nobody has joined yet.
	Connecting,      // Client: dialing the room.
	ConnectedDirect, // At least one peer over a direct UDP path.
	ConnectedRelay,  // Every peer through an iroh relay.
	Error,
};

struct PeerInfo {
	State state = State::Disconnected;
	std::string virtualIP;
	int pingMs = -1;
	bool direct = false;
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

// Whether the tunnel is turned on in the settings (and networking is, and this build has it). The ad
// hoc code checks this at the points where it then behaves differently.
bool IsEnabled();
// Whether this build has the tunnel at all.
bool IsAvailable();
Role GetRole();

// The ad hoc server to use: 127.0.0.1 while the tunnel is enabled, the configured one otherwise.
std::string EffectiveAdhocServer();
// Whether this PPSSPP should run the built-in ad hoc server and relay.
bool ShouldRunBuiltInServer();
// The port offset to use: at least 10000 while the tunnel is enabled (Android can't bind below 1024).
int EffectivePortOffset();

// Makes this device the host and opens a room, or, with one already open, copies its ticket again.
// The ticket goes to the clipboard as soon as it's ready (see Update).
void CreateRoom();
// Makes this device a client and joins the room whose ticket is in text. Returns false with a
// message if there's no valid ticket in it.
bool JoinRoom(const std::string &text, std::string *error);
// Whether text contains a room ticket.
bool LooksLikeTicket(const std::string &text);
// The open room's ticket, empty if none.
std::string CurrentTicket();

// Closes every connection.
void Disconnect();
// Ends the session at shutdown.
void Shutdown();
// Once a frame, on the UI thread: shows what happened (connections, the path, errors) on screen,
// copies a new ticket and holds the Android Wi-Fi lock while a session is on.
void Update();

Status GetStatus();

// A short text this device tells its connected peers: sent when a peer connects and again whenever it
// changes. The 60 FPS patch uses it (Core/FpsPatch.h), so the players can match.
void SetLocalInfo(const std::string &info);
// What each connected peer last told us (empty if nothing yet). The client has just the host's.
std::vector<std::string> PeerInfos();

}  // namespace P2PTunnel
