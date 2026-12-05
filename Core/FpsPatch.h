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

// The 60 FPS patch: a one-tap switch for a game's "60 FPS" code from the cheat database
// (PSP/Cheats/cheat.db), without going through the cheat list.
//
// Turning it on copies the game's best 60 FPS code into the game's cheat file (PSP/Cheats/<ID>.ini),
// enables it and turns cheats on. Turning it off disables it again. The patched code stays in the
// game's memory until it restarts, so going back to normal speed takes a restart.
//
// Online, players with different game speeds can break the game's connection, so over the P2P tunnel
// each side tells the other which 60 FPS code it runs (P2PTunnel::SetLocalInfo). A client follows the
// host: it turns on the same code if it has it, or off if the host doesn't use one, and warns when it
// can't match.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace FpsPatch {

enum class Availability {
	Checking,     // Reading the cheat database.
	NoDatabase,   // There's no PSP/Cheats/cheat.db.
	NotFound,     // The database has no 60 FPS code for this game.
	Available,
};

// Doesn't wait: the first call for a game starts reading the database in the background and returns
// Checking. gameID is the 9 character ID, like ULUS10176.
Availability Lookup(const std::string &gameID);
// The name of the code that will be used, once Available.
std::string CodeName(const std::string &gameID);

// Whether the game's cheat file has a 60 FPS code turned on, and cheats are on.
bool IsEnabled(const std::string &gameID);
// Turning on needs Lookup() == Available. error gets an English message on failure.
bool SetEnabled(const std::string &gameID, bool enable, std::string *error);

// Downloads the cheat database, from the same list the cheat screen uses.
void DownloadDatabase();
bool IsDownloading();
// The last download's error, English, or empty.
std::string DownloadError();

// Each frame from the emulator screen, with the running game's ID (empty when none). Tells the P2P
// tunnel peers our 60 FPS state, and as a client, matches the host's.
void Update(const std::string &gameID);

// The rest is for tests.

struct Code {
	std::string name;
	std::vector<std::string> lines;  // The cheat's lines after its _C line, comments included.
	uint64_t hash = 0;               // Of its code lines only, so the same code matches anywhere.
};

// Whether a cheat name is a 60 FPS code to turn on (not a "restore", "off" or "default" one, or a
// title or a comment). score ranks the candidates: higher is better.
bool IsFpsCodeName(std::string_view name, int *score);
// Finds the game's best 60 FPS code in a cheat database's text.
bool FindCode(std::string_view dbText, std::string_view gameID, Code *code);
// Hash of a cheat's code lines (_L and _M), 0 if it has none.
uint64_t HashCodeLines(const std::vector<std::string> &lines);

// What's sent to the peers: the game and the hash of the 60 FPS code in use (0 for none).
std::string MakeInfo(std::string_view gameID, uint64_t hash);
bool ParseInfo(std::string_view info, std::string *gameID, uint64_t *hash);

// The game's cheat file, with the code turned on or off. Returns the new text. For tests, and used by
// SetEnabled. code may be null when turning off.
std::string ApplyToCheatFile(std::string_view fileText, std::string_view gameID, const Code *code, bool enable);
// The hash of the 60 FPS code turned on in a cheat file's text, 0 if none.
uint64_t EnabledHashInCheatFile(std::string_view fileText);

}  // namespace FpsPatch
