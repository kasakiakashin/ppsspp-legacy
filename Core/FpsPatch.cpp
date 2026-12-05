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

#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>

#include "Common/Data/Format/JSONReader.h"
#include "Common/Data/Text/I18n.h"
#include "Common/File/DirListing.h"
#include "Common/File/FileUtil.h"
#include "Common/Log.h"
#include "Common/Net/HTTPRequest.h"
#include "Common/StringUtils.h"
#include "Common/System/OSD.h"
#include "Common/Thread/Promise.h"
#include "Common/Thread/ThreadManager.h"
#include "Common/TimeUtil.h"
#include "Core/Config.h"
#include "Core/CwCheat.h"
#include "Core/FpsPatch.h"
#include "Core/HLE/P2PTunnel.h"
#include "Core/RetroAchievements.h"
#include "Core/System.h"
#include "ext/xxhash.h"

namespace FpsPatch {

static const char kCheatListUrl[] = "https://metadata.ppsspp.org/cheats.json";
static const char kInfoPrefix[] = "FPS60";

static std::string AsciiLower(std::string_view s) {
	std::string out(s);
	for (char &c : out) {
		if (c >= 'A' && c <= 'Z')
			c = c - 'A' + 'a';
	}
	return out;
}

static std::string_view Trim(std::string_view s) {
	while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t'))
		s.remove_suffix(1);
	while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
		s.remove_prefix(1);
	return s;
}

static std::vector<std::string> SplitLines(std::string_view text) {
	if (text.size() >= 3 && text.substr(0, 3) == "\xEF\xBB\xBF")
		text.remove_prefix(3);
	std::vector<std::string> lines;
	size_t start = 0;
	while (start <= text.size()) {
		size_t end = text.find('\n', start);
		std::string_view line = text.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
		if (!line.empty() && line.back() == '\r')
			line.remove_suffix(1);
		lines.emplace_back(line);
		if (end == std::string_view::npos)
			break;
		start = end + 1;
	}
	// A final newline leaves an empty last line, which isn't a line.
	if (!lines.empty() && lines.back().empty())
		lines.pop_back();
	return lines;
}

static bool IsCheatNameLine(std::string_view line) {
	return line.size() >= 3 && line[0] == '_' && line[1] == 'C' && (line[2] == '0' || line[2] == '1');
}

static std::string_view CheatName(std::string_view line) {
	return Trim(line.size() > 3 ? line.substr(3) : std::string_view());
}

static bool IsValidGameID(std::string_view gameID) {
	if (gameID.size() != 9)
		return false;
	for (char c : gameID) {
		if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')))
			return false;
	}
	return true;
}

static std::string SectionLine(std::string_view gameID) {
	return "_S " + std::string(gameID.substr(0, 4)) + "-" + std::string(gameID.substr(4));
}

bool IsFpsCodeName(std::string_view name, int *score) {
	std::string_view ignored;
	if (DetectCheatTitle(name, &ignored) || DetectCheatPostComment(name, &ignored))
		return false;
	std::string lower = AsciiLower(name);
	if (lower.find("60 fps") == std::string::npos && lower.find("60fps") == std::string::npos)
		return false;
	// The databases pair each code with one that puts the original back, and mark the game's own
	// rate as the default. Those aren't what to turn on.
	static const char *const notThese[] = { "default", "disable", "restore", "original", "[off", "(off", "off]", "off)", "/60" };
	for (const char *word : notThese) {
		if (lower.find(word) != std::string::npos)
			return false;
	}
	int s = 10;
	if (lower.find("alpha") != std::string::npos || lower.find("beta") != std::string::npos || lower.find("test") != std::string::npos)
		s -= 4;
	if (lower.find("(old") != std::string::npos)
		s -= 3;
	if (lower.find("fixed") != std::string::npos)
		s += 2;
	// "Dragon Armour Fire At 60 FPS" is about one thing in the game, not its frame rate.
	if (!startsWith(lower, "60 fps") && !startsWith(lower, "60fps") && !startsWith(lower, "force 60 fps"))
		s -= 2;
	if (score)
		*score = s;
	return true;
}

uint64_t HashCodeLines(const std::vector<std::string> &lines) {
	std::string codes;
	for (const std::string &raw : lines) {
		std::string_view line = Trim(raw);
		if (IsCheatNameLine(line) || (line.size() >= 2 && line[0] == '_' && line[1] == 'S'))
			break;  // The next cheat (a comment after this one, say).
		if (line.size() < 2 || line[0] != '_' || (line[1] != 'L' && line[1] != 'M'))
			continue;
		std::string lower = AsciiLower(line);
		// Headings and notes are all zeros.
		if (lower.find_first_not_of("_lm 0x") == std::string::npos)
			continue;
		// Spacing doesn't matter, the numbers do.
		for (char c : lower) {
			if (c != ' ' && c != '\t')
				codes.push_back(c);
		}
		codes.push_back('\n');
	}
	if (codes.empty())
		return 0;
	uint64_t hash = XXH3_64bits(codes.data(), codes.size());
	return hash == 0 ? 1 : hash;
}

bool FindCode(std::string_view dbText, std::string_view gameID, Code *code) {
	if (!IsValidGameID(gameID))
		return false;
	const std::string section = SectionLine(gameID);

	struct Block {
		std::string name;
		std::vector<std::string> lines;
	};
	std::vector<Block> blocks;
	bool inSection = false;
	bool seenSection = false;

	size_t start = 0;
	while (start < dbText.size()) {
		size_t end = dbText.find('\n', start);
		std::string_view line = Trim(dbText.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start));
		start = end == std::string_view::npos ? dbText.size() : end + 1;
		if (line.size() >= 2 && line[0] == '_' && line[1] == 'S') {
			inSection = Trim(line) == section;
			if (inSection) {
				seenSection = true;
			} else if (seenSection) {
				break;  // Only the first entry for the game, like the cheat screen's import.
			}
			continue;
		}
		if (!inSection)
			continue;
		if (IsCheatNameLine(line)) {
			blocks.push_back({ std::string(CheatName(line)), {} });
		} else if (!blocks.empty() && !(line.size() >= 2 && line[0] == '_' && line[1] == 'G')) {
			blocks.back().lines.emplace_back(line);
		}
	}

	int bestScore = -1000;
	int best = -1;
	for (int i = 0; i < (int)blocks.size(); i++) {
		int score = 0;
		if (!IsFpsCodeName(blocks[i].name, &score) || HashCodeLines(blocks[i].lines) == 0)
			continue;
		if (score > bestScore) {
			bestScore = score;
			best = i;
		}
	}
	if (best < 0)
		return false;

	code->name = blocks[best].name;
	code->lines = blocks[best].lines;
	code->hash = HashCodeLines(code->lines);
	// Its comments ("Force FPS To Run At 60 FPS", a note about the CPU clock) come along, so the cheat
	// list shows them too.
	std::string_view ignored;
	for (int i = best + 1; i < (int)blocks.size() && DetectCheatPostComment(blocks[i].name, &ignored); i++) {
		code->lines.push_back("_C0 " + blocks[i].name);
		code->lines.insert(code->lines.end(), blocks[i].lines.begin(), blocks[i].lines.end());
	}
	return true;
}

// The lines of the cheat whose _C line is at index i, up to the next cheat or game.
static std::vector<std::string> CheatLinesAt(const std::vector<std::string> &lines, size_t i) {
	std::vector<std::string> out;
	for (size_t j = i + 1; j < lines.size(); j++) {
		std::string_view line = Trim(lines[j]);
		if (IsCheatNameLine(line) || (line.size() >= 2 && line[0] == '_' && line[1] == 'S'))
			break;
		out.push_back(lines[j]);
	}
	return out;
}

uint64_t EnabledHashInCheatFile(std::string_view fileText) {
	std::vector<std::string> lines = SplitLines(fileText);
	for (size_t i = 0; i < lines.size(); i++) {
		std::string_view line = Trim(lines[i]);
		if (!IsCheatNameLine(line) || line[2] != '1' || !IsFpsCodeName(CheatName(line), nullptr))
			continue;
		uint64_t hash = HashCodeLines(CheatLinesAt(lines, i));
		if (hash != 0)
			return hash;
	}
	return 0;
}

std::string ApplyToCheatFile(std::string_view fileText, std::string_view gameID, const Code *code, bool enable) {
	const bool bom = fileText.size() >= 3 && fileText.substr(0, 3) == "\xEF\xBB\xBF";
	const char *nl = fileText.find("\r\n") != std::string_view::npos ? "\r\n" : "\n";
	std::vector<std::string> lines = SplitLines(fileText);

	// One 60 FPS code at a time: turn off any that's on, then ours back on.
	for (std::string &line : lines) {
		std::string_view t = Trim(line);
		if (IsCheatNameLine(t) && t[2] == '1' && IsFpsCodeName(CheatName(t), nullptr))
			line = "_C0 " + std::string(CheatName(t));
	}

	if (enable && code) {
		bool found = false;
		for (size_t i = 0; i < lines.size() && !found; i++) {
			std::string_view t = Trim(lines[i]);
			if (IsCheatNameLine(t) && CheatName(t) == code->name && HashCodeLines(CheatLinesAt(lines, i)) == code->hash) {
				lines[i] = "_C1 " + code->name;
				found = true;
			}
		}
		if (!found) {
			bool hasGame = false;
			for (const std::string &line : lines) {
				if (line.size() >= 2 && line[0] == '_' && line[1] == 'S')
					hasGame = true;
			}
			if (!hasGame)
				lines.push_back(SectionLine(gameID));
			lines.push_back("_C1 " + code->name);
			lines.insert(lines.end(), code->lines.begin(), code->lines.end());
		}
	}

	std::string out = bom ? "\xEF\xBB\xBF" : "";
	for (const std::string &line : lines) {
		out += line;
		out += nl;
	}
	return out;
}

std::string MakeInfo(std::string_view gameID, uint64_t hash) {
	if (!IsValidGameID(gameID))
		return "";
	return StringFromFormat("%s %.*s %016llx", kInfoPrefix, (int)gameID.size(), gameID.data(), (unsigned long long)hash);
}

bool ParseInfo(std::string_view info, std::string *gameID, uint64_t *hash) {
	// "FPS60 ULUS10176 0123456789abcdef"
	const size_t prefixLen = sizeof(kInfoPrefix) - 1;
	if (info.size() != prefixLen + 1 + 9 + 1 + 16 || info.substr(0, prefixLen) != kInfoPrefix || info[prefixLen] != ' ' || info[prefixLen + 10] != ' ')
		return false;
	std::string_view id = info.substr(prefixLen + 1, 9);
	if (!IsValidGameID(id))
		return false;
	std::string hex(info.substr(prefixLen + 11));
	if (hex.find_first_not_of("0123456789abcdef") != std::string::npos)
		return false;
	*gameID = std::string(id);
	*hash = strtoull(hex.c_str(), nullptr, 16);
	return true;
}

// The rest runs on the UI thread, except the database read.

struct LookupEntry {
	Availability availability = Availability::Checking;
	Code code;
	uint64_t dbSize = 0;
	uint64_t dbMtime = 0;
	double checkedTime = 0.0;
};

static std::mutex g_mutex;
static std::map<std::string, LookupEntry> g_lookups;  // Under g_mutex.

struct EnabledEntry {
	uint64_t hash = 0;
	double readTime = -1000.0;
};
static std::map<std::string, EnabledEntry> g_enabled;

static std::shared_ptr<http::Request> g_listRequest;
static std::shared_ptr<http::Request> g_dbRequest;
static std::string g_downloadError;

static Path DatabasePath() {
	return GetSysDirectory(DIRECTORY_CHEATS) / "cheat.db";
}

static Path CheatFilePath(const std::string &gameID) {
	return GetSysDirectory(DIRECTORY_CHEATS) / (gameID + ".ini");
}

static void StartLookup(const std::string &gameID) {
	g_threadManager.EnqueueTask(new IndependentTask(TaskType::IO_BLOCKING, TaskPriority::LOW, [gameID]() {
		LookupEntry entry;
		entry.checkedTime = time_now_d();
		Path path = DatabasePath();
		File::FileInfo info;
		std::string text;
		if (!File::GetFileInfo(path, &info) || !info.exists || !File::ReadBinaryFileToString(path, &text)) {
			entry.availability = Availability::NoDatabase;
		} else {
			entry.dbSize = info.size;
			entry.dbMtime = info.mtime;
			entry.availability = FindCode(text, gameID, &entry.code) ? Availability::Available : Availability::NotFound;
			INFO_LOG(Log::CwCheats, "60 FPS patch for %s: %s", gameID.c_str(), entry.availability == Availability::Available ? entry.code.name.c_str() : "none");
		}
		std::lock_guard<std::mutex> guard(g_mutex);
		g_lookups[gameID] = entry;
	}));
}

static void PollDownload() {
	if (g_listRequest && g_listRequest->Done()) {
		std::shared_ptr<http::Request> request = g_listRequest;
		g_listRequest.reset();
		std::string data;
		request->buffer().TakeAll(&data);
		std::string url;
		json::JsonReader reader(data.c_str(), data.size());
		if (!request->Failed() && reader.ok()) {
			const JsonNode *dbs = reader.root().getArray("databases");
			if (dbs) {
				for (const JsonNode *node : dbs->value) {
					json::JsonGet db = node->value;
					url = db.getStringOr("url", "");
					if (startsWith(url, "https://"))
						break;
					url.clear();
				}
			}
		}
		if (url.empty()) {
			g_downloadError = "Could not get the list of cheat databases";
		} else {
			File::CreateFullPath(GetSysDirectory(DIRECTORY_CHEATS));
			g_dbRequest = g_DownloadManager.StartDownload(url, DatabasePath(), http::RequestFlags::ProgressBar, nullptr, "cheatdbdownload");
		}
	}
	if (g_dbRequest && g_dbRequest->Done()) {
		if (g_dbRequest->Failed()) {
			g_downloadError = "Could not download the cheat database";
		}
		g_dbRequest.reset();
		// Look again with the new database.
		std::lock_guard<std::mutex> guard(g_mutex);
		g_lookups.clear();
	}
}

void DownloadDatabase() {
	PollDownload();
	if (IsDownloading())
		return;
	g_downloadError.clear();
	g_listRequest = g_DownloadManager.StartDownload(kCheatListUrl, Path(), http::RequestFlags::KeepInMemory, nullptr, "cheatdblist");
}

bool IsDownloading() {
	PollDownload();
	return g_listRequest || g_dbRequest;
}

std::string DownloadError() {
	return g_downloadError;
}

Availability Lookup(const std::string &gameID) {
	PollDownload();
	if (!IsValidGameID(gameID))
		return Availability::NotFound;
	std::unique_lock<std::mutex> guard(g_mutex);
	auto it = g_lookups.find(gameID);
	if (it == g_lookups.end()) {
		g_lookups[gameID] = LookupEntry();
		guard.unlock();
		StartLookup(gameID);
		return Availability::Checking;
	}
	LookupEntry &entry = it->second;
	if (entry.availability != Availability::Checking && time_now_d() - entry.checkedTime > 3.0) {
		// The database may have been replaced since (from the cheat screen, say). A quick look at
		// its size and time, not a read.
		entry.checkedTime = time_now_d();
		File::FileInfo info;
		bool exists = File::GetFileInfo(DatabasePath(), &info) && info.exists;
		bool changed = entry.availability == Availability::NoDatabase ? exists : (!exists || info.size != entry.dbSize || info.mtime != entry.dbMtime);
		if (changed) {
			Availability previous = entry.availability;
			entry = LookupEntry();
			guard.unlock();
			StartLookup(gameID);
			// Keep showing the old answer until the new one is in, rather than flickering.
			return previous;
		}
	}
	return entry.availability;
}

std::string CodeName(const std::string &gameID) {
	std::lock_guard<std::mutex> guard(g_mutex);
	auto it = g_lookups.find(gameID);
	return it != g_lookups.end() && it->second.availability == Availability::Available ? it->second.code.name : "";
}

static uint64_t EnabledHash(const std::string &gameID) {
	EnabledEntry &entry = g_enabled[gameID];
	// The cheat screen can change the file too, so read it again now and then. It's small.
	if (time_now_d() - entry.readTime > 2.0) {
		std::string text;
		entry.hash = File::ReadTextFileToString(CheatFilePath(gameID), &text) ? EnabledHashInCheatFile(text) : 0;
		entry.readTime = time_now_d();
	}
	return entry.hash;
}

static bool CheatsCanRun() {
	return g_Config.bEnableCheats && !Achievements::HardcoreModeActive();
}

bool IsEnabled(const std::string &gameID) {
	if (!IsValidGameID(gameID))
		return false;
	return CheatsCanRun() && EnabledHash(gameID) != 0;
}

bool SetEnabled(const std::string &gameID, bool enable, std::string *error) {
	if (!IsValidGameID(gameID)) {
		*error = "This game has no ID to look up";
		return false;
	}
	Code code;
	if (enable) {
		if (Achievements::HardcoreModeActive()) {
			*error = "Cheats can't be used in hardcore mode";
			return false;
		}
		std::lock_guard<std::mutex> guard(g_mutex);
		auto it = g_lookups.find(gameID);
		if (it == g_lookups.end() || it->second.availability != Availability::Available) {
			*error = "No 60 FPS code for this game in the cheat database";
			return false;
		}
		code = it->second.code;
	}

	Path path = CheatFilePath(gameID);
	File::CreateFullPath(GetSysDirectory(DIRECTORY_CHEATS));
	std::string text;
	if (!File::ReadBinaryFileToString(path, &text)) {
		// A new file, like the cheat engine makes: with a BOM.
		text = "\xEF\xBB\xBF\n";
	}
	std::string updated = ApplyToCheatFile(text, gameID, enable ? &code : nullptr, enable);
	if (updated != text && !File::WriteStringToFile(false, updated, path)) {
		*error = "Could not write the cheat file";
		return false;
	}

	if (enable) {
		g_Config.bEnableCheats = true;
	}
	g_Config.bReloadCheats = true;
	EnabledEntry &entry = g_enabled[gameID];
	entry.hash = EnabledHashInCheatFile(updated);
	entry.readTime = time_now_d();
	return true;
}

// Online matching state.
static double g_nextUpdate = 0.0;
static uint64_t g_handledHostHash = 0;
static bool g_handledHost = false;
static double g_mismatchSince = 0.0;
static bool g_warnedMismatch = false;

void Update(const std::string &gameID) {
	const double now = time_now_d();
	if (now < g_nextUpdate)
		return;
	g_nextUpdate = now + 0.5;

	if (!P2PTunnel::IsEnabled() || !IsValidGameID(gameID)) {
		P2PTunnel::SetLocalInfo("");
		g_handledHost = false;
		g_mismatchSince = 0.0;
		g_warnedMismatch = false;
		return;
	}

	// Start the lookup early, so matching the host doesn't have to wait.
	Lookup(gameID);
	uint64_t ours = CheatsCanRun() ? EnabledHash(gameID) : 0;
	P2PTunnel::SetLocalInfo(MakeInfo(gameID, ours));

	auto cw = GetI18NCategory(I18NCat::CWCHEATS);
	std::vector<std::string> infos = P2PTunnel::PeerInfos();
	bool mismatch = false;
	for (const std::string &info : infos) {
		std::string theirGame;
		uint64_t theirs = 0;
		if (!ParseInfo(info, &theirGame, &theirs) || theirGame != gameID)
			continue;  // An older PPSSPP, or another game.
		if (theirs != ours)
			mismatch = true;

		if (P2PTunnel::GetRole() != P2PTunnel::Role::Client)
			continue;
		// The client follows the host, once per change of the host's.
		if (theirs == ours) {
			g_handledHost = false;
			continue;
		}
		if (g_handledHost && g_handledHostHash == theirs)
			continue;
		g_handledHost = true;
		g_handledHostHash = theirs;

		std::string error;
		if (theirs == 0) {
			if (SetEnabled(gameID, false, &error)) {
				g_OSD.Show(OSDType::MESSAGE_WARNING, cw->T("60 FPS turned off to match the host"), cw->T("Restart the game to go back to normal speed"), 8.0f, "fps60match");
			}
		} else {
			Availability availability = Lookup(gameID);
			bool same = false;
			{
				std::lock_guard<std::mutex> guard(g_mutex);
				auto it = g_lookups.find(gameID);
				same = it != g_lookups.end() && it->second.availability == Availability::Available && it->second.code.hash == theirs;
			}
			if (availability == Availability::Checking) {
				g_handledHost = false;  // Try again once the database is read.
			} else if (same && SetEnabled(gameID, true, &error)) {
				g_OSD.Show(OSDType::MESSAGE_SUCCESS, cw->T("60 FPS turned on to match the host"), 5.0f, "fps60match");
			} else {
				g_OSD.Show(OSDType::MESSAGE_WARNING, cw->T("The host uses a 60 FPS patch you don't have"), cw->T("Use the same cheat database as the host, or online play may break"), 10.0f, "fps60match");
			}
		}
	}

	// The host only warns, and only if a client stays different (a client matches within a second).
	if (P2PTunnel::GetRole() == P2PTunnel::Role::Host) {
		if (!mismatch) {
			g_mismatchSince = 0.0;
			g_warnedMismatch = false;
		} else if (g_mismatchSince == 0.0) {
			g_mismatchSince = now;
		} else if (!g_warnedMismatch && now - g_mismatchSince > 8.0) {
			g_warnedMismatch = true;
			g_OSD.Show(OSDType::MESSAGE_WARNING, cw->T("A player's 60 FPS patch doesn't match yours"), cw->T("Online play may break"), 10.0f, "fps60match");
		}
	}
}

}  // namespace FpsPatch
