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

// Keeps game saves (and, optionally, save states) the same on two devices. Two ways:
//
// - P2P: straight between two devices over the P2P tunnel (Core/HLE/P2PTunnel), while both are
//   connected. The host waits, the client starts it. Nothing is stored anywhere else.
// - Google Drive: through the app's own hidden folder on the user's Drive (appDataFolder), so the
//   devices don't have to be on at the same time. Sign-in is Google's device flow: the app shows a
//   code, and the user enters it at google.com/device on any phone or computer.
//
// Both compare the same thing. A save is a unit: a SAVEDATA folder, or one save state file. Each
// side knows, per unit, a content hash and the time that version was made. Where the hashes
// differ, the newer one wins; the copy it replaces goes to PSP/SYSTEM/SAVESYNC_BACKUP first.
// Deleting a save isn't synced.

#include <cstdint>
#include <string>
#include <vector>

namespace SaveSync {

enum class Method {
	P2P = 0,
	GoogleDrive = 1,
};

enum class Phase {
	Idle,
	WaitingForPeer,  // P2P host: waiting for the partner to start.
	Connecting,
	Comparing,
	Transferring,
	Done,
	Failed,
};

struct Status {
	Phase phase = Phase::Idle;
	int sent = 0;
	int received = 0;
	int total = 0;  // Units that have to move, both ways.
	// An error when Failed. Both are English, translated by the UI (I18NCat::SYSTEM).
	std::string message;
};

// P2P. The host has to choose to wait: it never takes a sync it didn't ask for.
void StartP2PHost();
void StartP2PClient();

// Google Drive. Needs a sign-in first (GetDriveLogin() == SignedIn).
void StartDrive();

void Cancel();
Status GetStatus();
bool IsBusy();

enum class DriveLogin {
	NotConfigured,   // No OAuth client ID in this build or in the config.
	SignedOut,
	WaitingForUser,  // Showing a code (DriveUserCode) to enter at DriveVerificationUrl.
	SignedIn,
};

DriveLogin GetDriveLogin();
void StartDriveLogin();
void DriveSignOut();
std::string DriveUserCode();
std::string DriveVerificationUrl();
// The last sign-in error, if the sign-in went back to SignedOut because of one. English.
std::string DriveLoginError();

// Stops the worker. At app shutdown.
void Shutdown();

// The rest is for tests.

struct UnitInfo {
	std::string id;      // "SAVEDATA/<folder>" or "PPSSPP_STATE/<file>"
	int64_t mtime = 0;   // When this version was made (unix seconds).
	uint64_t hash = 0;
};

enum class Direction {
	None,
	Send,
	Receive,
};

// What to do with a unit, given our and the other side's version (either can be missing, id empty).
// The same answer on both sides, mirrored.
Direction Decide(const UnitInfo &local, const UnitInfo &remote);

std::string EncodeManifest(const std::vector<UnitInfo> &units);
bool DecodeManifest(const std::string &data, std::vector<UnitInfo> *units);

// A unit's files, packed into one blob (compressed). Names are relative to the unit.
struct UnitFile {
	std::string name;
	std::string data;
};
std::string PackFiles(const std::vector<UnitFile> &files);
bool UnpackFiles(const std::string &blob, std::vector<UnitFile> *files);

}  // namespace SaveSync
