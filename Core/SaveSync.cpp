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

// See SaveSync.h for what this does. Everything slow runs on one worker thread at a time (g_thread):
// the UI only starts things and polls GetStatus() / GetDriveLogin().

#include "ppsspp_config.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "Common/Net/SocketCompat.h"
#include "Common/Data/Encoding/Compression.h"
#include "Common/Data/Format/JSONReader.h"
#include "Common/File/DirListing.h"
#include "Common/File/FileUtil.h"
#include "Common/Log.h"
#include "Common/Net/HTTPRequest.h"
#include "Common/StringUtils.h"
#include "Common/Thread/ThreadUtil.h"
#include "Common/TimeUtil.h"
#include "Core/Config.h"
#include "Core/HLE/P2PTunnel.h"
#include "Core/SaveSync.h"
#include "Core/System.h"
#include "ext/xxhash.h"

namespace SaveSync {

// The tunnel forwards this port from the client to the host (kForwardedPorts in P2PTunnel.cpp).
static const uint16_t kSyncPort = 27314;
static const char *const kSavedataPrefix = "SAVEDATA/";
static const char *const kStatePrefix = "PPSSPP_STATE/";
static const char kPackMagic[] = "PPSSPPSAVE1";
// Nothing a save would come close to. Stops a bad length from making us allocate gigabytes.
static const uint32_t kMaxMessage = 256 * 1024 * 1024;

// Worker state.
static std::mutex g_mutex;
static std::thread g_thread;
static std::atomic<bool> g_cancel{ false };
static std::atomic<bool> g_busy{ false };
static Status g_status;

static void SetPhase(Phase phase) {
	std::lock_guard<std::mutex> guard(g_mutex);
	g_status.phase = phase;
}

static void Fail(const std::string &message) {
	std::lock_guard<std::mutex> guard(g_mutex);
	g_status.phase = Phase::Failed;
	g_status.message = message;
	WARN_LOG(Log::System, "Save sync failed: %s", message.c_str());
}

static void CountTransfer(bool sent) {
	std::lock_guard<std::mutex> guard(g_mutex);
	if (sent) {
		g_status.sent++;
	} else {
		g_status.received++;
	}
}

Status GetStatus() {
	std::lock_guard<std::mutex> guard(g_mutex);
	return g_status;
}

bool IsBusy() {
	return g_busy;
}

void Cancel() {
	g_cancel = true;
}

static void StartWorker(Phase firstPhase, std::function<void()> work) {
	if (g_busy) {
		return;
	}
	if (g_thread.joinable()) {
		g_thread.join();
	}
	{
		std::lock_guard<std::mutex> guard(g_mutex);
		g_status = Status();
		g_status.phase = firstPhase;
	}
	g_cancel = false;
	g_busy = true;
	g_thread = std::thread([work]() {
		SetCurrentThreadName("SaveSync");
		work();
		g_busy = false;
	});
}

// Unit decisions, manifests and packing.

Direction Decide(const UnitInfo &local, const UnitInfo &remote) {
	if (local.id.empty() && remote.id.empty()) {
		return Direction::None;
	}
	if (remote.id.empty()) {
		return Direction::Send;
	}
	if (local.id.empty()) {
		return Direction::Receive;
	}
	if (local.hash == remote.hash) {
		return Direction::None;
	}
	if (local.mtime != remote.mtime) {
		return local.mtime > remote.mtime ? Direction::Send : Direction::Receive;
	}
	// Made in the same second. Any rule works, as long as both sides pick the same copy.
	return local.hash > remote.hash ? Direction::Send : Direction::Receive;
}

// A name from the other side, or from a pack: one plain path component. Nothing that climbs out
// of the folder it's written to.
static bool IsSafeName(std::string_view name) {
	if (name.empty() || name.size() > 128 || name == "." || name == "..") {
		return false;
	}
	for (char c : name) {
		if (c == '/' || c == '\\' || c == ':' || (unsigned char)c < 32) {
			return false;
		}
	}
	return true;
}

static bool IsValidUnitId(std::string_view id) {
	if (startsWith(id, kSavedataPrefix)) {
		return IsSafeName(id.substr(strlen(kSavedataPrefix)));
	}
	if (startsWith(id, kStatePrefix)) {
		std::string_view name = id.substr(strlen(kStatePrefix));
		return IsSafeName(name) && endsWith(name, ".ppst");
	}
	return false;
}

static bool IsStateUnit(std::string_view id) {
	return startsWith(id, kStatePrefix);
}

std::string EncodeManifest(const std::vector<UnitInfo> &units) {
	std::string out;
	for (const UnitInfo &unit : units) {
		out += StringFromFormat("%s\t%lld\t%016llx\n", unit.id.c_str(), (long long)unit.mtime, (unsigned long long)unit.hash);
	}
	return out;
}

bool DecodeManifest(const std::string &data, std::vector<UnitInfo> *units) {
	units->clear();
	std::vector<std::string_view> lines;
	SplitString(data, '\n', lines);
	for (std::string_view line : lines) {
		if (line.empty()) {
			continue;
		}
		std::vector<std::string_view> fields;
		SplitString(line, '\t', fields);
		if (fields.size() != 3 || !IsValidUnitId(fields[0])) {
			return false;
		}
		UnitInfo unit;
		unit.id = std::string(fields[0]);
		unit.mtime = strtoll(std::string(fields[1]).c_str(), nullptr, 10);
		unit.hash = strtoull(std::string(fields[2]).c_str(), nullptr, 16);
		units->push_back(unit);
	}
	return true;
}

static void AppendU32(std::string *out, uint32_t value) {
	for (int i = 0; i < 4; i++) {
		out->push_back((char)((value >> (i * 8)) & 0xFF));
	}
}

static uint32_t ReadU32(const char *p) {
	const unsigned char *u = (const unsigned char *)p;
	return (uint32_t)u[0] | ((uint32_t)u[1] << 8) | ((uint32_t)u[2] << 16) | ((uint32_t)u[3] << 24);
}

// Uncompressed, files in name order. Its hash is the unit's hash, so it's the same on every device
// that has the same files.
static std::string PackRaw(std::vector<UnitFile> files) {
	std::sort(files.begin(), files.end(), [](const UnitFile &a, const UnitFile &b) { return a.name < b.name; });
	std::string out(kPackMagic, sizeof(kPackMagic));
	AppendU32(&out, (uint32_t)files.size());
	for (const UnitFile &file : files) {
		AppendU32(&out, (uint32_t)file.name.size());
		out += file.name;
		AppendU32(&out, (uint32_t)file.data.size());
		out += file.data;
	}
	return out;
}

static bool UnpackRaw(const std::string &raw, std::vector<UnitFile> *files) {
	files->clear();
	size_t pos = sizeof(kPackMagic);
	if (raw.size() < pos + 4 || memcmp(raw.data(), kPackMagic, sizeof(kPackMagic)) != 0) {
		return false;
	}
	uint32_t count = ReadU32(raw.data() + pos);
	pos += 4;
	for (uint32_t i = 0; i < count; i++) {
		if (raw.size() < pos + 4) {
			return false;
		}
		uint32_t nameLen = ReadU32(raw.data() + pos);
		pos += 4;
		if (raw.size() < pos + nameLen + 4) {
			return false;
		}
		UnitFile file;
		file.name = raw.substr(pos, nameLen);
		pos += nameLen;
		uint32_t dataLen = ReadU32(raw.data() + pos);
		pos += 4;
		if (raw.size() < pos + dataLen || !IsSafeName(file.name)) {
			return false;
		}
		file.data = raw.substr(pos, dataLen);
		pos += dataLen;
		files->push_back(std::move(file));
	}
	return pos == raw.size();
}

std::string PackFiles(const std::vector<UnitFile> &files) {
	std::string compressed;
	compress_string(PackRaw(files), &compressed, 6);
	return compressed;
}

bool UnpackFiles(const std::string &blob, std::vector<UnitFile> *files) {
	std::string raw;
	if (!decompress_string(blob, &raw, kMaxMessage)) {
		return false;
	}
	return UnpackRaw(raw, files);
}

// The local side: which units there are, and what we know about each.

struct KnownUnit {
	uint64_t stamp = 0;  // The files' names, sizes and modification times, hashed.
	uint64_t hash = 0;
	int64_t mtime = 0;
};

static Path DatabasePath() {
	return GetSysDirectory(DIRECTORY_SYSTEM) / "savesync.ini";
}

static std::map<std::string, KnownUnit> LoadDatabase() {
	std::map<std::string, KnownUnit> db;
	std::string data;
	if (!File::ReadTextFileToString(DatabasePath(), &data)) {
		return db;
	}
	std::vector<std::string_view> lines;
	SplitString(data, '\n', lines);
	for (std::string_view line : lines) {
		std::vector<std::string_view> fields;
		SplitString(line, '\t', fields);
		if (fields.size() != 4 || !IsValidUnitId(fields[0])) {
			continue;
		}
		KnownUnit known;
		known.stamp = strtoull(std::string(fields[1]).c_str(), nullptr, 16);
		known.hash = strtoull(std::string(fields[2]).c_str(), nullptr, 16);
		known.mtime = strtoll(std::string(fields[3]).c_str(), nullptr, 10);
		db[std::string(fields[0])] = known;
	}
	return db;
}

static void SaveDatabase(const std::map<std::string, KnownUnit> &db) {
	std::string data;
	for (const auto &entry : db) {
		data += StringFromFormat("%s\t%016llx\t%016llx\t%lld\n", entry.first.c_str(), (unsigned long long)entry.second.stamp, (unsigned long long)entry.second.hash, (long long)entry.second.mtime);
	}
	File::WriteStringToFile(true, data, DatabasePath());
}

static Path UnitPath(const std::string &id) {
	if (IsStateUnit(id)) {
		return GetSysDirectory(DIRECTORY_SAVESTATE) / id.substr(strlen(kStatePrefix));
	}
	return GetSysDirectory(DIRECTORY_SAVEDATA) / id.substr(strlen(kSavedataPrefix));
}

// The unit's files, without reading them.
static std::vector<File::FileInfo> ListUnitFiles(const std::string &id) {
	std::vector<File::FileInfo> files;
	Path path = UnitPath(id);
	if (IsStateUnit(id)) {
		File::FileInfo info;
		if (File::GetFileInfo(path, &info) && !info.isDirectory) {
			info.name = path.GetFilename();
			files.push_back(info);
		}
		return files;
	}
	std::vector<File::FileInfo> entries;
	File::GetFilesInDir(path, &entries);
	for (const File::FileInfo &entry : entries) {
		// Game saves are flat. Anything else in there isn't the game's.
		if (!entry.isDirectory && IsSafeName(entry.name)) {
			files.push_back(entry);
		}
	}
	return files;
}

static void StampUnit(const std::vector<File::FileInfo> &files, uint64_t *stamp, int64_t *newest) {
	std::string text;
	*newest = 0;
	std::vector<File::FileInfo> sorted = files;
	std::sort(sorted.begin(), sorted.end(), [](const File::FileInfo &a, const File::FileInfo &b) { return a.name < b.name; });
	for (const File::FileInfo &file : sorted) {
		text += StringFromFormat("%s:%llu:%llu;", file.name.c_str(), (unsigned long long)file.size, (unsigned long long)file.mtime);
		*newest = std::max(*newest, (int64_t)file.mtime);
	}
	*stamp = XXH3_64bits(text.data(), text.size());
}

static bool ReadUnitFiles(const std::string &id, std::vector<UnitFile> *out) {
	out->clear();
	for (const File::FileInfo &info : ListUnitFiles(id)) {
		UnitFile file;
		file.name = info.name;
		if (!File::ReadBinaryFileToString(info.fullName.empty() ? UnitPath(id) : info.fullName, &file.data)) {
			return false;
		}
		out->push_back(std::move(file));
	}
	return true;
}

static bool IsStateFileToSync(const std::string &name) {
	// Not the backups the state code keeps on its own (undo states, the load undo), nor half-written ones.
	return endsWith(name, ".ppst") && !endsWith(name, ".undo.ppst") && name != "load_undo.ppst" && IsSafeName(name);
}

// Lists our units, hashing only the ones whose files changed since we last looked.
static std::vector<UnitInfo> ScanLocal(bool includeStates, std::map<std::string, KnownUnit> *db) {
	std::vector<std::string> ids;
	std::vector<File::FileInfo> entries;
	File::GetFilesInDir(GetSysDirectory(DIRECTORY_SAVEDATA), &entries);
	for (const File::FileInfo &entry : entries) {
		if (entry.isDirectory && IsSafeName(entry.name)) {
			ids.push_back(kSavedataPrefix + entry.name);
		}
	}
	if (includeStates) {
		entries.clear();
		File::GetFilesInDir(GetSysDirectory(DIRECTORY_SAVESTATE), &entries);
		for (const File::FileInfo &entry : entries) {
			if (!entry.isDirectory && IsStateFileToSync(entry.name)) {
				ids.push_back(kStatePrefix + entry.name);
			}
		}
	}

	std::vector<UnitInfo> units;
	for (const std::string &id : ids) {
		if (g_cancel) {
			break;
		}
		std::vector<File::FileInfo> files = ListUnitFiles(id);
		if (files.empty()) {
			continue;
		}
		uint64_t stamp;
		int64_t newest;
		StampUnit(files, &stamp, &newest);
		UnitInfo unit;
		unit.id = id;
		auto known = db->find(id);
		if (known != db->end() && known->second.stamp == stamp) {
			// Unchanged since we last hashed it, or since a sync wrote it: then it keeps the time
			// it was made on the other device, not when we wrote it here.
			unit.hash = known->second.hash;
			unit.mtime = known->second.mtime;
		} else {
			std::vector<UnitFile> contents;
			if (!ReadUnitFiles(id, &contents)) {
				WARN_LOG(Log::System, "Save sync: couldn't read %s, skipping it", id.c_str());
				continue;
			}
			std::string raw = PackRaw(contents);
			unit.hash = XXH3_64bits(raw.data(), raw.size());
			unit.mtime = newest;
			(*db)[id] = KnownUnit{ stamp, unit.hash, unit.mtime };
		}
		units.push_back(unit);
	}
	return units;
}

static bool CopyFileContents(const Path &from, const Path &to) {
	std::string data;
	return File::ReadBinaryFileToString(from, &data) && File::WriteDataToFile(false, data.data(), data.size(), to);
}

// Keeps the copy we're about to replace, in case the newer one wasn't the one the user wanted.
// One backup per unit: the previous one goes.
static void BackUpUnit(const std::string &id) {
	std::vector<File::FileInfo> files = ListUnitFiles(id);
	if (files.empty()) {
		return;
	}
	Path backupRoot = GetSysDirectory(DIRECTORY_SYSTEM) / "SAVESYNC_BACKUP";
	if (IsStateUnit(id)) {
		Path dir = backupRoot / "PPSSPP_STATE";
		File::CreateFullPath(dir);
		CopyFileContents(UnitPath(id), dir / id.substr(strlen(kStatePrefix)));
		return;
	}
	Path dir = backupRoot / "SAVEDATA" / id.substr(strlen(kSavedataPrefix));
	if (File::Exists(dir)) {
		File::DeleteDirRecursively(dir);
	}
	File::CreateFullPath(dir);
	for (const File::FileInfo &file : files) {
		CopyFileContents(file.fullName, dir / file.name);
	}
}

// Writes a unit that came from the other side, after checking it's what they said it was.
static bool ApplyUnit(const UnitInfo &unit, const std::string &blob, std::map<std::string, KnownUnit> *db) {
	std::string raw;
	std::vector<UnitFile> files;
	if (!decompress_string(blob, &raw, kMaxMessage) || XXH3_64bits(raw.data(), raw.size()) != unit.hash || !UnpackRaw(raw, &files) || files.empty()) {
		ERROR_LOG(Log::System, "Save sync: %s arrived damaged, not written", unit.id.c_str());
		return false;
	}
	if (IsStateUnit(unit.id) && (files.size() != 1 || files[0].name != unit.id.substr(strlen(kStatePrefix)))) {
		return false;
	}

	BackUpUnit(unit.id);
	if (IsStateUnit(unit.id)) {
		File::CreateFullPath(GetSysDirectory(DIRECTORY_SAVESTATE));
		if (!File::WriteDataToFile(false, files[0].data.data(), files[0].data.size(), UnitPath(unit.id))) {
			return false;
		}
	} else {
		Path dir = UnitPath(unit.id);
		// The other side's folder is the whole save: files it doesn't have go.
		for (const File::FileInfo &old : ListUnitFiles(unit.id)) {
			File::Delete(old.fullName, true);
		}
		File::CreateFullPath(dir);
		for (const UnitFile &file : files) {
			if (!File::WriteDataToFile(false, file.data.data(), file.data.size(), dir / file.name)) {
				return false;
			}
		}
	}

	// Remember it as the other side's version, so the next scan doesn't take the time we wrote it
	// as the time it was made.
	uint64_t stamp;
	int64_t newest;
	StampUnit(ListUnitFiles(unit.id), &stamp, &newest);
	(*db)[unit.id] = KnownUnit{ stamp, unit.hash, unit.mtime };
	INFO_LOG(Log::System, "Save sync: wrote %s", unit.id.c_str());
	return true;
}

static std::vector<UnitInfo> FilterStates(const std::vector<UnitInfo> &units) {
	std::vector<UnitInfo> out;
	for (const UnitInfo &unit : units) {
		if (!IsStateUnit(unit.id)) {
			out.push_back(unit);
		}
	}
	return out;
}

struct Plan {
	std::vector<UnitInfo> send;     // Ours, newer.
	std::vector<UnitInfo> receive;  // Theirs, newer.
};

static Plan MakePlan(const std::vector<UnitInfo> &local, const std::vector<UnitInfo> &remote) {
	std::map<std::string, std::pair<UnitInfo, UnitInfo>> all;
	for (const UnitInfo &unit : local) {
		all[unit.id].first = unit;
	}
	for (const UnitInfo &unit : remote) {
		all[unit.id].second = unit;
	}
	Plan plan;
	for (const auto &entry : all) {
		switch (Decide(entry.second.first, entry.second.second)) {
		case Direction::Send: plan.send.push_back(entry.second.first); break;
		case Direction::Receive: plan.receive.push_back(entry.second.second); break;
		default: break;
		}
	}
	return plan;
}

static bool GameIsRunning() {
	// A running game holds its save in memory and writes it back whenever it likes, over what we'd
	// have put there.
	return PSP_IsInited();
}

// What a unit travels as, over P2P and on Drive: its info, then the packed files.
static std::string EncodeUnitMessage(const UnitInfo &unit, const std::string &blob) {
	return StringFromFormat("%s\n%lld\n%016llx\n", unit.id.c_str(), (long long)unit.mtime, (unsigned long long)unit.hash) + blob;
}

static bool DecodeUnitMessage(const std::string &message, UnitInfo *unit, std::string *blob) {
	size_t a = message.find('\n');
	size_t b = a == std::string::npos ? a : message.find('\n', a + 1);
	size_t c = b == std::string::npos ? b : message.find('\n', b + 1);
	if (c == std::string::npos) {
		return false;
	}
	unit->id = message.substr(0, a);
	unit->mtime = strtoll(message.substr(a + 1, b - a - 1).c_str(), nullptr, 10);
	unit->hash = strtoull(message.substr(b + 1, c - b - 1).c_str(), nullptr, 16);
	*blob = message.substr(c + 1);
	return IsValidUnitId(unit->id);
}

static bool PackLocalUnit(const UnitInfo &unit, std::string *message) {
	std::vector<UnitFile> files;
	if (!ReadUnitFiles(unit.id, &files)) {
		return false;
	}
	*message = EncodeUnitMessage(unit, PackFiles(files));
	return true;
}

static std::string Summary(int sent, int received) {
	if (sent == 0 && received == 0) {
		return "Everything was already the same";
	}
	return StringFromFormat("%d sent, %d received", sent, received);
}

// P2P.

enum MessageType : uint8_t {
	MSG_HELLO = 1,     // "PPSSPP-SAVESYNC-1 <states 0/1>"
	MSG_MANIFEST = 2,
	MSG_UNIT = 3,
	MSG_DONE = 4,
	MSG_ERROR = 5,
};

static const char *const kHello = "PPSSPP-SAVESYNC-1";

class Connection {
public:
	explicit Connection(SOCKET fd) : fd_(fd) {}
	~Connection() {
		if (fd_ != INVALID_SOCKET) {
			closesocket(fd_);
		}
	}

	bool Send(uint8_t type, const std::string &payload) {
		std::string header(1, (char)type);
		AppendU32(&header, (uint32_t)payload.size());
		return SendAll(header.data(), header.size()) && SendAll(payload.data(), payload.size());
	}

	// Gives up on cancel, or when the other side goes quiet for timeoutSeconds.
	bool Receive(uint8_t *type, std::string *payload, double timeoutSeconds = 120.0) {
		char header[5];
		if (!ReceiveAll(header, 5, timeoutSeconds)) {
			return false;
		}
		*type = (uint8_t)header[0];
		uint32_t size = ReadU32(header + 1);
		if (size > kMaxMessage) {
			return false;
		}
		payload->resize(size);
		return size == 0 || ReceiveAll(&(*payload)[0], size, timeoutSeconds);
	}

private:
	bool SendAll(const char *data, size_t size) {
		while (size > 0) {
			if (g_cancel) {
				return false;
			}
			int chunk = (int)std::min(size, (size_t)(256 * 1024));
			int n = send(fd_, data, chunk, MSG_NOSIGNAL);
			if (n <= 0) {
				return false;
			}
			data += n;
			size -= n;
		}
		return true;
	}

	bool ReceiveAll(char *data, size_t size, double timeoutSeconds) {
		double deadline = time_now_d() + timeoutSeconds;
		while (size > 0) {
			if (g_cancel || time_now_d() > deadline) {
				return false;
			}
			fd_set readSet;
			FD_ZERO(&readSet);
			FD_SET(fd_, &readSet);
			timeval tv{ 0, 250 * 1000 };
			int ready = select((int)fd_ + 1, &readSet, nullptr, nullptr, &tv);
			if (ready < 0) {
				return false;
			}
			if (ready == 0) {
				continue;
			}
			int n = recv(fd_, data, (int)std::min(size, (size_t)(256 * 1024)), 0);
			if (n <= 0) {
				return false;
			}
			data += n;
			size -= n;
			deadline = time_now_d() + timeoutSeconds;
		}
		return true;
	}

	SOCKET fd_;
};

static sockaddr_in LoopbackAddress() {
	sockaddr_in addr{};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(kSyncPort);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	return addr;
}

// Both sides, once connected. The client sends first, then the host: never both at once, so
// neither can get stuck sending to a side that isn't reading.
static void RunP2PSession(Connection &conn, bool isHost) {
	SetPhase(Phase::Comparing);
	std::map<std::string, KnownUnit> db = LoadDatabase();
	const bool ourStates = g_Config.bSaveSyncStates;
	std::vector<UnitInfo> local = ScanLocal(ourStates, &db);
	SaveDatabase(db);
	if (g_cancel) {
		Fail("Cancelled");
		return;
	}

	std::string hello = StringFromFormat("%s %d", kHello, ourStates ? 1 : 0);
	auto sendIntro = [&]() {
		return conn.Send(MSG_HELLO, hello) && conn.Send(MSG_MANIFEST, EncodeManifest(local));
	};
	std::vector<UnitInfo> remote;
	bool theirStates = false;
	auto receiveIntro = [&]() -> bool {
		uint8_t type;
		std::string payload;
		if (!conn.Receive(&type, &payload) || type != MSG_HELLO || !startsWith(payload, kHello)) {
			Fail("The other device isn't running a compatible version");
			return false;
		}
		theirStates = endsWith(payload, " 1");
		if (!conn.Receive(&type, &payload) || type != MSG_MANIFEST || !DecodeManifest(payload, &remote)) {
			Fail("Lost the connection");
			return false;
		}
		return true;
	};

	if (isHost) {
		if (!receiveIntro() || !sendIntro()) {
			if (GetStatus().phase != Phase::Failed) {
				Fail("Lost the connection");
			}
			return;
		}
	} else {
		if (!sendIntro()) {
			Fail("The host isn't waiting for a sync. Ask them to tap \"Wait for sync\"");
			return;
		}
		if (!receiveIntro()) {
			return;
		}
	}

	// States only if both sides want them: otherwise one would push all of its states onto a device
	// that didn't ask for any.
	if (!ourStates || !theirStates) {
		local = FilterStates(local);
		remote = FilterStates(remote);
	}
	Plan plan = MakePlan(local, remote);
	{
		std::lock_guard<std::mutex> guard(g_mutex);
		g_status.total = (int)(plan.send.size() + plan.receive.size());
		g_status.phase = Phase::Transferring;
	}
	std::map<std::string, UnitInfo> expected;
	for (const UnitInfo &unit : plan.receive) {
		expected[unit.id] = unit;
	}

	auto sendUnits = [&]() -> bool {
		for (const UnitInfo &unit : plan.send) {
			std::string message;
			if (!PackLocalUnit(unit, &message)) {
				conn.Send(MSG_ERROR, "Couldn't read " + unit.id);
				Fail("Couldn't read a save on this device");
				return false;
			}
			if (!conn.Send(MSG_UNIT, message)) {
				Fail("Lost the connection");
				return false;
			}
			CountTransfer(true);
		}
		return conn.Send(MSG_DONE, "") || (Fail("Lost the connection"), false);
	};
	auto receiveUnits = [&]() -> bool {
		while (true) {
			uint8_t type;
			std::string payload;
			if (!conn.Receive(&type, &payload)) {
				Fail(g_cancel ? "Cancelled" : "Lost the connection");
				return false;
			}
			if (type == MSG_DONE) {
				return true;
			}
			if (type != MSG_UNIT) {
				Fail("The other device stopped the sync");
				return false;
			}
			UnitInfo unit;
			std::string blob;
			// Only what we agreed to take: the other side can't write anything else here.
			auto want = expected.end();
			if (DecodeUnitMessage(payload, &unit, &blob)) {
				want = expected.find(unit.id);
			}
			if (want == expected.end() || want->second.hash != unit.hash || !ApplyUnit(unit, blob, &db)) {
				Fail("A save arrived damaged");
				SaveDatabase(db);
				return false;
			}
			expected.erase(want);
			CountTransfer(false);
		}
	};

	bool ok = isHost ? (receiveUnits() && sendUnits()) : (sendUnits() && receiveUnits());
	SaveDatabase(db);
	if (!ok) {
		return;
	}
	Status status = GetStatus();
	std::lock_guard<std::mutex> guard(g_mutex);
	g_status.phase = Phase::Done;
	g_status.message = Summary(status.sent, status.received);
}

void StartP2PHost() {
	if (GameIsRunning()) {
		Fail("Close the game before syncing saves");
		return;
	}
	if (!P2PTunnel::IsEnabled() || P2PTunnel::GetRole() != P2PTunnel::Role::Host) {
		Fail("Turn on the P2P tunnel as the host first (Networking settings)");
		return;
	}
	StartWorker(Phase::WaitingForPeer, []() {
		SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		int one = 1;
		setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof(one));
		sockaddr_in addr = LoopbackAddress();
		if (listener == INVALID_SOCKET || bind(listener, (sockaddr *)&addr, sizeof(addr)) != 0 || listen(listener, 1) != 0) {
			if (listener != INVALID_SOCKET) {
				closesocket(listener);
			}
			Fail(StringFromFormat("Port %d is in use", kSyncPort));
			return;
		}
		// The tunnel connects to us here when the client starts. Give them ten minutes.
		double deadline = time_now_d() + 600.0;
		SOCKET fd = INVALID_SOCKET;
		while (!g_cancel && time_now_d() < deadline) {
			fd_set readSet;
			FD_ZERO(&readSet);
			FD_SET(listener, &readSet);
			timeval tv{ 0, 250 * 1000 };
			if (select((int)listener + 1, &readSet, nullptr, nullptr, &tv) > 0) {
				fd = accept(listener, nullptr, nullptr);
				break;
			}
		}
		closesocket(listener);
		if (fd == INVALID_SOCKET) {
			Fail(g_cancel ? "Cancelled" : "Nobody started a sync");
			return;
		}
		Connection conn(fd);
		RunP2PSession(conn, true);
	});
}

void StartP2PClient() {
	if (GameIsRunning()) {
		Fail("Close the game before syncing saves");
		return;
	}
	P2PTunnel::Status tunnel = P2PTunnel::GetStatus();
	bool connected = tunnel.state == P2PTunnel::State::ConnectedDirect || tunnel.state == P2PTunnel::State::ConnectedRelay;
	if (!P2PTunnel::IsEnabled() || P2PTunnel::GetRole() != P2PTunnel::Role::Client || !connected) {
		Fail("Connect the P2P tunnel as the client first (Networking settings)");
		return;
	}
	StartWorker(Phase::Connecting, []() {
		SOCKET fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		sockaddr_in addr = LoopbackAddress();
		if (fd == INVALID_SOCKET || connect(fd, (sockaddr *)&addr, sizeof(addr)) != 0) {
			if (fd != INVALID_SOCKET) {
				closesocket(fd);
			}
			Fail("Connect the P2P tunnel as the client first (Networking settings)");
			return;
		}
		Connection conn(fd);
		RunP2PSession(conn, false);
	});
}

// Google Drive.

static const char *const kDeviceCodeUrl = "https://oauth2.googleapis.com/device/code";
static const char *const kTokenUrl = "https://oauth2.googleapis.com/token";
static const char *const kFilesUrl = "https://www.googleapis.com/drive/v3/files";
static const char *const kUploadUrl = "https://www.googleapis.com/upload/drive/v3/files";
// Only the app's own hidden folder: we can't see or touch anything else on the user's Drive.
static const char *const kDriveScope = "https://www.googleapis.com/auth/drive.appdata";

#ifndef PPSSPP_GDRIVE_CLIENT_ID
#define PPSSPP_GDRIVE_CLIENT_ID ""
#endif
#ifndef PPSSPP_GDRIVE_CLIENT_SECRET
#define PPSSPP_GDRIVE_CLIENT_SECRET ""
#endif

static std::string ClientId() {
	return g_Config.sGoogleDriveClientId.empty() ? PPSSPP_GDRIVE_CLIENT_ID : g_Config.sGoogleDriveClientId;
}

static std::string ClientSecret() {
	// Not a secret for an app people install: Google issues one to "TV and limited input" clients anyway.
	return g_Config.sGoogleDriveClientSecret.empty() ? PPSSPP_GDRIVE_CLIENT_SECRET : g_Config.sGoogleDriveClientSecret;
}

static Path TokenPath() {
	return GetSysDirectory(DIRECTORY_SYSTEM) / "gdrive_token.txt";
}

static std::mutex g_loginMutex;
static DriveLogin g_loginState = DriveLogin::SignedOut;
static bool g_loginStateKnown = false;
static std::string g_userCode;
static std::string g_verificationUrl;
static std::string g_loginError;
static std::thread g_loginThread;
static std::atomic<bool> g_loginCancel{ false };

static std::string UrlEncode(std::string_view text) {
	std::string out;
	for (unsigned char c : text) {
		if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
			out.push_back((char)c);
		} else {
			out += StringFromFormat("%%%02X", c);
		}
	}
	return out;
}

struct HttpResult {
	int code = 0;
	std::string body;
};

// Blocking, on the worker. Stops early if cancel turns true.
static HttpResult Http(http::RequestMethod method, const std::string &url, const std::string &body, const std::string &mime, const std::vector<std::pair<std::string, std::string>> &headers, const std::atomic<bool> &cancel) {
	HttpResult result;
	std::shared_ptr<http::Request> request = http::CreateStandaloneRequest(method, url, body, mime, "savesync");
	if (!request) {
		result.code = -1;
		result.body = "HTTPS isn't available";
		return result;
	}
	for (const auto &header : headers) {
		request->AddHeader(header.first, header.second);
	}
	request->Start();
	while (!request->Done()) {
		if (cancel) {
			request->Cancel();
		}
		sleep_ms(20, "savesync-http");
	}
	request->Join();
	result.code = request->ResultCode();
	request->buffer().TakeAll(&result.body);
	return result;
}

static HttpResult PostForm(const std::string &url, const std::string &form, const std::atomic<bool> &cancel) {
	return Http(http::RequestMethod::POST, url, form, "application/x-www-form-urlencoded", {}, cancel);
}

static void SetLogin(DriveLogin state, const std::string &error = "") {
	std::lock_guard<std::mutex> guard(g_loginMutex);
	g_loginState = state;
	g_loginStateKnown = true;
	g_loginError = error;
	if (state != DriveLogin::WaitingForUser) {
		g_userCode.clear();
		g_verificationUrl.clear();
	}
}

DriveLogin GetDriveLogin() {
	if (ClientId().empty()) {
		return DriveLogin::NotConfigured;
	}
	std::lock_guard<std::mutex> guard(g_loginMutex);
	if (!g_loginStateKnown) {
		g_loginState = File::Exists(TokenPath()) ? DriveLogin::SignedIn : DriveLogin::SignedOut;
		g_loginStateKnown = true;
	}
	return g_loginState;
}

std::string DriveUserCode() {
	std::lock_guard<std::mutex> guard(g_loginMutex);
	return g_userCode;
}

std::string DriveVerificationUrl() {
	std::lock_guard<std::mutex> guard(g_loginMutex);
	return g_verificationUrl;
}

std::string DriveLoginError() {
	std::lock_guard<std::mutex> guard(g_loginMutex);
	return g_loginError;
}

static void StopLoginThread() {
	g_loginCancel = true;
	if (g_loginThread.joinable()) {
		g_loginThread.join();
	}
	g_loginCancel = false;
}

void StartDriveLogin() {
	if (ClientId().empty()) {
		return;
	}
	StopLoginThread();
	SetLogin(DriveLogin::WaitingForUser);
	g_loginThread = std::thread([]() {
		SetCurrentThreadName("DriveLogin");
		const std::string clientId = ClientId();
		HttpResult codeResult = PostForm(kDeviceCodeUrl, "client_id=" + UrlEncode(clientId) + "&scope=" + UrlEncode(kDriveScope), g_loginCancel);
		json::JsonReader codeJson(codeResult.body.c_str(), codeResult.body.size());
		if (codeResult.code != 200 || !codeJson.ok()) {
			SetLogin(DriveLogin::SignedOut, "Couldn't reach Google");
			ERROR_LOG(Log::System, "Drive sign-in: device code request failed (%d): %s", codeResult.code, codeResult.body.c_str());
			return;
		}
		json::JsonGet root = codeJson.root();
		std::string deviceCode = root.getStringOr("device_code", "");
		int interval = std::max(root.getInt("interval", 5), 1);
		double deadline = time_now_d() + root.getInt("expires_in", 1800);
		{
			std::lock_guard<std::mutex> guard(g_loginMutex);
			g_userCode = root.getStringOr("user_code", "");
			g_verificationUrl = root.getStringOr("verification_url", root.getStringOr("verification_uri", "https://www.google.com/device"));
		}

		// Then ask until the user has entered the code (or gives up).
		const std::string form = "client_id=" + UrlEncode(clientId) + "&client_secret=" + UrlEncode(ClientSecret()) +
			"&device_code=" + UrlEncode(deviceCode) + "&grant_type=" + UrlEncode("urn:ietf:params:oauth:grant-type:device_code");
		while (!g_loginCancel && time_now_d() < deadline) {
			for (int i = 0; i < interval * 10 && !g_loginCancel; i++) {
				sleep_ms(100, "drive-login");
			}
			if (g_loginCancel) {
				break;
			}
			HttpResult tokenResult = PostForm(kTokenUrl, form, g_loginCancel);
			json::JsonReader tokenJson(tokenResult.body.c_str(), tokenResult.body.size());
			if (!tokenJson.ok()) {
				continue;  // A network hiccup. Try again on the next round.
			}
			json::JsonGet token = tokenJson.root();
			std::string refreshToken = token.getStringOr("refresh_token", "");
			if (tokenResult.code == 200 && !refreshToken.empty()) {
				File::WriteStringToFile(true, refreshToken, TokenPath());
				SetLogin(DriveLogin::SignedIn);
				INFO_LOG(Log::System, "Drive sign-in: done");
				return;
			}
			std::string error = token.getStringOr("error", "");
			if (error == "slow_down") {
				interval += 5;
			} else if (error != "authorization_pending") {
				SetLogin(DriveLogin::SignedOut, error == "access_denied" ? "Sign-in was declined" : "Sign-in failed");
				ERROR_LOG(Log::System, "Drive sign-in failed (%d): %s", tokenResult.code, tokenResult.body.c_str());
				return;
			}
		}
		SetLogin(DriveLogin::SignedOut, g_loginCancel ? "" : "The code expired");
	});
}

void DriveSignOut() {
	StopLoginThread();
	File::Delete(TokenPath(), true);
	SetLogin(DriveLogin::SignedOut);
}

static bool GetAccessToken(std::string *accessToken) {
	std::string refreshToken;
	if (!File::ReadTextFileToString(TokenPath(), &refreshToken)) {
		Fail("Sign in to Google Drive first");
		return false;
	}
	refreshToken = std::string(StripSpaces(refreshToken));
	HttpResult result = PostForm(kTokenUrl, "client_id=" + UrlEncode(ClientId()) + "&client_secret=" + UrlEncode(ClientSecret()) +
		"&refresh_token=" + UrlEncode(refreshToken) + "&grant_type=refresh_token", g_cancel);
	json::JsonReader reader(result.body.c_str(), result.body.size());
	if (result.code == 200 && reader.ok()) {
		*accessToken = reader.root().getStringOr("access_token", "");
		if (!accessToken->empty()) {
			return true;
		}
	}
	if (reader.ok() && std::string(reader.root().getStringOr("error", "")) == "invalid_grant") {
		// Revoked, or expired (in a test project, after a week). Signing in again fixes it.
		File::Delete(TokenPath(), true);
		SetLogin(DriveLogin::SignedOut, "Google Drive signed you out. Sign in again");
		Fail("Google Drive signed you out. Sign in again");
	} else {
		Fail(g_cancel ? "Cancelled" : "Couldn't reach Google");
	}
	return false;
}

struct DriveFile {
	std::string fileId;
	UnitInfo info;
};

static bool ListDrive(const std::string &accessToken, std::vector<DriveFile> *files) {
	files->clear();
	std::string pageToken;
	do {
		std::string url = std::string(kFilesUrl) + "?spaces=appDataFolder&pageSize=1000&fields=" + UrlEncode("nextPageToken,files(id,name,appProperties)");
		if (!pageToken.empty()) {
			url += "&pageToken=" + UrlEncode(pageToken);
		}
		HttpResult result = Http(http::RequestMethod::GET, url, "", "", { { "Authorization", "Bearer " + accessToken } }, g_cancel);
		json::JsonReader reader(result.body.c_str(), result.body.size());
		if (result.code != 200 || !reader.ok()) {
			ERROR_LOG(Log::System, "Drive: listing failed (%d): %s", result.code, result.body.c_str());
			return false;
		}
		json::JsonGet root = reader.root();
		pageToken = root.getStringOr("nextPageToken", "");
		const JsonNode *list = root.getArray("files");
		if (list) {
			for (const JsonNode *node : list->value) {
				json::JsonGet file = node->value;
				json::JsonGet props = file.getDict("appProperties");
				DriveFile entry;
				entry.fileId = file.getStringOr("id", "");
				entry.info.id = file.getStringOr("name", "");
				entry.info.mtime = strtoll(props.getStringOr("mtime", "0"), nullptr, 10);
				entry.info.hash = strtoull(props.getStringOr("hash", "0"), nullptr, 16);
				if (!entry.fileId.empty() && IsValidUnitId(entry.info.id)) {
					files->push_back(entry);
				}
			}
		}
	} while (!pageToken.empty() && !g_cancel);
	return !g_cancel;
}

static bool UploadToDrive(const std::string &accessToken, const UnitInfo &unit, const std::string &existingId, const std::string &message) {
	const std::string boundary = "ppsspp-savesync-boundary-7c1f";
	std::string props = StringFromFormat("\"appProperties\":{\"mtime\":\"%lld\",\"hash\":\"%016llx\"}", (long long)unit.mtime, (unsigned long long)unit.hash);
	// Unit ids are checked (IsValidUnitId) and have nothing JSON would need escaped but these.
	std::string name = ReplaceAll(ReplaceAll(unit.id, "\\", "\\\\"), "\"", "\\\"");
	std::string metadata = existingId.empty() ? "{\"name\":\"" + name + "\",\"parents\":[\"appDataFolder\"]," + props + "}" : "{" + props + "}";
	std::string body = "--" + boundary + "\r\nContent-Type: application/json; charset=UTF-8\r\n\r\n" + metadata +
		"\r\n--" + boundary + "\r\nContent-Type: application/octet-stream\r\n\r\n" + message + "\r\n--" + boundary + "--\r\n";
	std::vector<std::pair<std::string, std::string>> headers = { { "Authorization", "Bearer " + accessToken } };
	std::string url = std::string(kUploadUrl);
	if (existingId.empty()) {
		url += "?uploadType=multipart";
	} else {
		url += "/" + existingId + "?uploadType=multipart";
		// An update is a PATCH, which Android's HTTP stack won't send. Google takes this instead.
		headers.push_back({ "X-HTTP-Method-Override", "PATCH" });
	}
	HttpResult result = Http(http::RequestMethod::POST, url, body, "multipart/related; boundary=" + boundary, headers, g_cancel);
	if (result.code != 200) {
		ERROR_LOG(Log::System, "Drive: upload of %s failed (%d): %s", unit.id.c_str(), result.code, result.body.c_str());
		return false;
	}
	return true;
}

static void RunDriveSync() {
	SetPhase(Phase::Connecting);
	std::string accessToken;
	if (!GetAccessToken(&accessToken)) {
		return;
	}

	SetPhase(Phase::Comparing);
	std::vector<DriveFile> driveFiles;
	if (!ListDrive(accessToken, &driveFiles)) {
		Fail(g_cancel ? "Cancelled" : "Couldn't read the saves on Google Drive");
		return;
	}
	std::map<std::string, KnownUnit> db = LoadDatabase();
	const bool includeStates = g_Config.bSaveSyncStates;
	std::vector<UnitInfo> local = ScanLocal(includeStates, &db);
	SaveDatabase(db);
	std::vector<UnitInfo> remote;
	std::map<std::string, std::string> fileIds;
	for (const DriveFile &file : driveFiles) {
		if (includeStates || !IsStateUnit(file.info.id)) {
			remote.push_back(file.info);
			fileIds[file.info.id] = file.fileId;
		}
	}
	Plan plan = MakePlan(local, remote);
	{
		std::lock_guard<std::mutex> guard(g_mutex);
		g_status.total = (int)(plan.send.size() + plan.receive.size());
		g_status.phase = Phase::Transferring;
	}

	for (const UnitInfo &unit : plan.send) {
		std::string message;
		if (g_cancel) {
			break;
		}
		if (!PackLocalUnit(unit, &message) || !UploadToDrive(accessToken, unit, fileIds[unit.id], message)) {
			Fail(g_cancel ? "Cancelled" : "Couldn't upload to Google Drive");
			SaveDatabase(db);
			return;
		}
		CountTransfer(true);
	}
	for (const UnitInfo &unit : plan.receive) {
		if (g_cancel) {
			break;
		}
		HttpResult result = Http(http::RequestMethod::GET, std::string(kFilesUrl) + "/" + fileIds[unit.id] + "?alt=media", "", "", { { "Authorization", "Bearer " + accessToken } }, g_cancel);
		UnitInfo got;
		std::string blob;
		if (result.code != 200 || !DecodeUnitMessage(result.body, &got, &blob) || got.id != unit.id || !ApplyUnit(got, blob, &db)) {
			ERROR_LOG(Log::System, "Drive: download of %s failed (%d)", unit.id.c_str(), result.code);
			Fail(g_cancel ? "Cancelled" : "Couldn't download from Google Drive");
			SaveDatabase(db);
			return;
		}
		CountTransfer(false);
	}
	SaveDatabase(db);
	if (g_cancel) {
		Fail("Cancelled");
		return;
	}
	Status status = GetStatus();
	std::lock_guard<std::mutex> guard(g_mutex);
	g_status.phase = Phase::Done;
	g_status.message = Summary(status.sent, status.received);
}

void StartDrive() {
	if (GameIsRunning()) {
		Fail("Close the game before syncing saves");
		return;
	}
	if (GetDriveLogin() != DriveLogin::SignedIn) {
		Fail("Sign in to Google Drive first");
		return;
	}
	StartWorker(Phase::Connecting, &RunDriveSync);
}

void Shutdown() {
	g_cancel = true;
	if (g_thread.joinable()) {
		g_thread.join();
	}
	StopLoginThread();
}

}  // namespace SaveSync
