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

#include <cstdint>
#include <map>
#include <string>
#include <string_view>

// Mirrors PSP/SAVEDATA to a PPSSPP_Saves folder on the user's Google Drive, one Drive folder per
// save folder. Runs on its own thread; nothing here blocks the caller except SyncGameBeforeBoot().
//
// Each save folder is synced as a whole. If only one side changed since the last sync, that side
// wins; if both did (or there was no earlier sync), the side with the newest file wins. Before a
// download replaces a local save, the local copy goes to PSP/SAVEDATA_BACKUP/<folder>_<time>/.
namespace GoogleDriveSync {

enum class Phase {
	Off,        // Sync turned off, or not signed in.
	Idle,       // Signed in, nothing synced yet this session.
	Syncing,
	Done,       // The last sync finished; see Status::finishedAt.
	Failed,     // See Status::error.
};

struct Status {
	Phase phase = Phase::Off;
	std::string error;      // English, for translation in the SYSTEM category.
	int64_t finishedAt = 0; // Local time_t of the last finished sync.
	int uploaded = 0;
	int downloaded = 0;
};

Status GetStatus();
bool IsBusy();

// True when sync is on and an account is connected.
bool IsActive();

// Syncs every folder in PSP/SAVEDATA.
void SyncAllNow();
// Syncs the folders of one game (folder names starting with gameID). Blocks for up to
// timeoutSeconds, for use on the loading thread before the game starts.
void SyncGameBeforeBoot(const std::string &gameID, double timeoutSeconds);
// A save folder was just written by the game. Uploaded a moment later, in the background.
void NotifySaved(const std::string &folderName);
// The game is closing: uploads its folders.
void NotifyGameExit(const std::string &gameID);

void Shutdown();

// Exposed for tests.
int64_t ParseRfc3339(std::string_view text);
std::string FormatRfc3339(int64_t t);
bool IsSafeName(std::string_view name);

enum class Direction {
	None,
	Upload,
	Download,
};
// A folder's files, name -> MD5 (lowercase hex). base is how they were after the last sync
// (empty if never). The newest times are time_t.
Direction Decide(const std::map<std::string, std::string> &local, int64_t localNewest,
	const std::map<std::string, std::string> &remote, int64_t remoteNewest,
	const std::map<std::string, std::string> &base);

}  // namespace GoogleDriveSync
