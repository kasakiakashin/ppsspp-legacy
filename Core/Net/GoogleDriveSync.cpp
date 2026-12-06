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

#include "ppsspp_config.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include "Common/Crypto/md5.h"
#include "Common/Data/Format/JSONReader.h"
#include "Common/File/DirListing.h"
#include "Common/File/FileUtil.h"
#include "Common/Log.h"
#include "Common/Net/HTTPRequest.h"
#include "Common/StringUtils.h"
#include "Common/Thread/ThreadUtil.h"
#include "Common/TimeUtil.h"
#include "Core/Config.h"
#include "Core/Net/GoogleDriveAuth.h"
#include "Core/Net/GoogleDriveConfig.h"
#include "Core/Net/GoogleDriveSync.h"
#include "Core/SaveSync.h"
#include "Core/System.h"

namespace GoogleDriveSync {

using GoogleDriveAuth::UrlEncode;

static const char *const kFilesUrl = "https://www.googleapis.com/drive/v3/files";
static const char *const kUploadUrl = "https://www.googleapis.com/upload/drive/v3/files";
static const char *const kFolderMime = "application/vnd.google-apps.folder";
// How long after the game's last save write we wait before uploading, so a save made of several
// writes goes up once.
static const double kSaveSettleSeconds = 3.0;
// A save folder holds a few small files. Anything bigger isn't one.
static const size_t kMaxFileSize = 64 * 1024 * 1024;

// Remote and local view of one file.
struct RemoteFile {
	std::string id;
	std::string md5;
	int64_t mtime = 0;
};
struct LocalFile {
	Path path;
	std::string md5;
	int64_t mtime = 0;
};

using FileHashes = std::map<std::string, std::string>;

struct Job {
	enum class Kind { All, Game, Folder };
	Kind kind = Kind::All;
	std::string arg;
	std::shared_ptr<std::atomic<bool>> done;
	std::shared_ptr<std::atomic<bool>> cancel;
};

static std::mutex g_mutex;
static std::condition_variable g_cond;
static std::thread g_thread;
static bool g_quit = false;
static std::deque<Job> g_jobs;
static std::map<std::string, double> g_dirty;  // Folder name -> when the game last wrote it.
static std::atomic<bool> g_busy{ false };
static std::atomic<bool> g_shutdownCancel{ false };
static Status g_status;
static std::string g_rootFolderId;

// ----- Helpers that don't touch the network -----

bool IsSafeName(std::string_view name) {
	if (name.empty() || name.size() > 128 || name == "." || name == "..") {
		return false;
	}
	for (char c : name) {
		if (c == '/' || c == '\\' || c == ':' || c == '"' || (unsigned char)c < 32) {
			return false;
		}
	}
	return true;
}

// Days since 1970-01-01 for a proleptic Gregorian date (Howard Hinnant's algorithm).
static int64_t DaysFromCivil(int64_t y, unsigned m, unsigned d) {
	y -= m <= 2;
	const int64_t era = (y >= 0 ? y : y - 399) / 400;
	const unsigned yoe = (unsigned)(y - era * 400);
	const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + (int64_t)doe - 719468;
}

static void CivilFromDays(int64_t z, int64_t *y, unsigned *m, unsigned *d) {
	z += 719468;
	const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
	const unsigned doe = (unsigned)(z - era * 146097);
	const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	const unsigned mp = (5 * doy + 2) / 153;
	*d = doy - (153 * mp + 2) / 5 + 1;
	*m = mp < 10 ? mp + 3 : mp - 9;
	*y = (int64_t)yoe + era * 400 + (*m <= 2);
}

int64_t ParseRfc3339(std::string_view text) {
	int y, mo, d, h, mi, s;
	std::string str(text);
	if (sscanf(str.c_str(), "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &s) != 6) {
		return 0;
	}
	int64_t t = DaysFromCivil(y, (unsigned)mo, (unsigned)d) * 86400 + h * 3600 + mi * 60 + s;
	// Google always answers in UTC ("Z"), but handle an offset anyway.
	size_t tpos = str.find('T');
	size_t zone = str.find_first_of("+-", tpos);
	if (zone != std::string::npos) {
		int zh = 0, zm = 0;
		if (sscanf(str.c_str() + zone + 1, "%d:%d", &zh, &zm) >= 1) {
			int64_t offset = zh * 3600 + zm * 60;
			t += str[zone] == '+' ? -offset : offset;
		}
	}
	return t;
}

std::string FormatRfc3339(int64_t t) {
	int64_t days = t >= 0 ? t / 86400 : (t - 86399) / 86400;
	int64_t secs = t - days * 86400;
	int64_t y;
	unsigned m, d;
	CivilFromDays(days, &y, &m, &d);
	return StringFromFormat("%04d-%02d-%02dT%02d:%02d:%02d.000Z", (int)y, m, d, (int)(secs / 3600), (int)(secs / 60 % 60), (int)(secs % 60));
}

Direction Decide(const FileHashes &local, int64_t localNewest, const FileHashes &remote, int64_t remoteNewest, const FileHashes &base) {
	if (local == remote) {
		return Direction::None;
	}
	if (remote.empty()) {
		return Direction::Upload;
	}
	if (local.empty()) {
		return Direction::Download;
	}
	if (!base.empty()) {
		const bool localChanged = local != base;
		const bool remoteChanged = remote != base;
		if (localChanged && !remoteChanged) {
			return Direction::Upload;
		}
		if (remoteChanged && !localChanged) {
			return Direction::Download;
		}
	}
	// Both changed, or we never synced this folder: the newest file wins. Ties stay local.
	return remoteNewest > localNewest ? Direction::Download : Direction::Upload;
}

static std::string JsonEscape(const std::string &text) {
	std::string out;
	for (char c : text) {
		if (c == '"' || c == '\\') {
			out.push_back('\\');
		}
		out.push_back(c);
	}
	return out;
}

static std::string Md5Hex(const std::string &data) {
	unsigned char digest[16];
	ppsspp_md5((unsigned char *)data.data(), (int)data.size(), digest);
	std::string out;
	for (unsigned char b : digest) {
		out += StringFromFormat("%02x", b);
	}
	return out;
}

// ----- State: how each folder was after its last sync -----

static Path StatePath() {
	return GetSysDirectory(DIRECTORY_SYSTEM) / "ppsspp_gdrive_sync.txt";
}

// One line per file: folder, name and MD5, tab-separated.
static std::map<std::string, FileHashes> LoadState() {
	std::map<std::string, FileHashes> state;
	std::string text;
	if (!File::ReadTextFileToString(StatePath(), &text)) {
		return state;
	}
	std::vector<std::string> lines;
	SplitString(text, '\n', lines);
	for (const std::string &line : lines) {
		std::vector<std::string> parts;
		SplitString(line, '\t', parts);
		if (parts.size() == 3) {
			state[parts[0]][parts[1]] = std::string(StripSpaces(parts[2]));
		}
	}
	return state;
}

static void SaveState(const std::map<std::string, FileHashes> &state) {
	std::string text;
	for (const auto &folder : state) {
		for (const auto &file : folder.second) {
			text += folder.first + "\t" + file.first + "\t" + file.second + "\n";
		}
	}
	File::WriteStringToFile(true, text, StatePath());
}

// ----- Status -----

static void SetPhase(Phase phase, const std::string &error = "") {
	std::lock_guard<std::mutex> guard(g_mutex);
	g_status.phase = phase;
	g_status.error = error;
	if (phase == Phase::Syncing) {
		g_status.uploaded = 0;
		g_status.downloaded = 0;
	} else if (phase == Phase::Done) {
		g_status.finishedAt = (int64_t)time(nullptr);
	}
}

Status GetStatus() {
	std::lock_guard<std::mutex> guard(g_mutex);
	Status status = g_status;
	if (!IsActive() && status.phase != Phase::Syncing) {
		status.phase = Phase::Off;
	} else if (status.phase == Phase::Off) {
		status.phase = Phase::Idle;
	}
	return status;
}

bool IsBusy() {
	return g_busy;
}

bool IsActive() {
	return g_Config.iSaveSyncMethod == (int)SaveSync::Method::GoogleDrive && GoogleDriveAuth::GetState() == GoogleDriveAuth::State::SignedIn;
}

// ----- Drive calls -----

struct HttpResult {
	int code = 0;
	std::string body;
};

class DriveSession {
public:
	explicit DriveSession(const std::atomic<bool> &cancel) : cancel_(cancel) {}

	bool Connect(std::string *error) {
		return GoogleDriveAuth::GetAccessToken(&token_, error, cancel_);
	}

	bool Cancelled() const {
		return cancel_ || g_shutdownCancel;
	}

	// Renews the access token and tries again once if Google says it's no good.
	HttpResult Call(http::RequestMethod method, const std::string &url, const std::string &body = "", const std::string &mime = "", bool patch = false) {
		HttpResult result = CallOnce(method, url, body, mime, patch);
		if (result.code == 401) {
			GoogleDriveAuth::InvalidateAccessToken();
			std::string error;
			if (GoogleDriveAuth::GetAccessToken(&token_, &error, cancel_)) {
				result = CallOnce(method, url, body, mime, patch);
			}
		}
		return result;
	}

private:
	HttpResult CallOnce(http::RequestMethod method, const std::string &url, const std::string &body, const std::string &mime, bool patch) {
		HttpResult result;
		std::shared_ptr<http::Request> request = http::CreateStandaloneRequest(method, url, body, mime, "gdrive-sync");
		if (!request) {
			result.code = -1;
			return result;
		}
		request->AddHeader("Authorization", "Bearer " + token_);
		if (patch) {
			// Android's HTTP stack won't send PATCH. Google takes this instead.
			request->AddHeader("X-HTTP-Method-Override", "PATCH");
		}
		request->Start();
		while (!request->Done()) {
			if (Cancelled()) {
				request->Cancel();
			}
			sleep_ms(20, "gdrive-sync");
		}
		request->Join();
		result.code = request->ResultCode();
		request->buffer().TakeAll(&result.body);
		return result;
	}

	const std::atomic<bool> &cancel_;
	std::string token_;
};

static bool FindOrCreateRoot(DriveSession &session, std::string *rootId) {
	if (!g_rootFolderId.empty()) {
		*rootId = g_rootFolderId;
		return true;
	}
	std::string q = std::string("name='") + GOOGLE_DRIVE_ROOT_FOLDER + "' and mimeType='" + kFolderMime + "' and trashed=false and 'root' in parents";
	HttpResult result = session.Call(http::RequestMethod::GET, std::string(kFilesUrl) + "?fields=" + UrlEncode("files(id)") + "&q=" + UrlEncode(q));
	json::JsonReader reader(result.body.c_str(), result.body.size());
	if (result.code != 200 || !reader.ok()) {
		ERROR_LOG(Log::System, "Google Drive: looking for the %s folder failed (%d): %s", GOOGLE_DRIVE_ROOT_FOLDER, result.code, result.body.c_str());
		return false;
	}
	const JsonNode *files = reader.root().getArray("files");
	if (files) {
		for (const JsonNode *node : files->value) {
			json::JsonGet file = node->value;
			std::string id = file.getStringOr("id", "");
			if (!id.empty()) {
				g_rootFolderId = id;
				*rootId = id;
				return true;
			}
		}
	}
	std::string metadata = std::string("{\"name\":\"") + GOOGLE_DRIVE_ROOT_FOLDER + "\",\"mimeType\":\"" + kFolderMime + "\"}";
	result = session.Call(http::RequestMethod::POST, std::string(kFilesUrl) + "?fields=id", metadata, "application/json; charset=UTF-8");
	json::JsonReader created(result.body.c_str(), result.body.size());
	if (result.code != 200 || !created.ok()) {
		ERROR_LOG(Log::System, "Google Drive: creating the %s folder failed (%d): %s", GOOGLE_DRIVE_ROOT_FOLDER, result.code, result.body.c_str());
		return false;
	}
	g_rootFolderId = created.root().getStringOr("id", "");
	*rootId = g_rootFolderId;
	return !rootId->empty();
}

static bool CreateFolder(DriveSession &session, const std::string &parentId, const std::string &name, std::string *id) {
	std::string metadata = "{\"name\":\"" + JsonEscape(name) + "\",\"mimeType\":\"" + kFolderMime + "\",\"parents\":[\"" + parentId + "\"]}";
	HttpResult result = session.Call(http::RequestMethod::POST, std::string(kFilesUrl) + "?fields=id", metadata, "application/json; charset=UTF-8");
	json::JsonReader reader(result.body.c_str(), result.body.size());
	if (result.code != 200 || !reader.ok()) {
		ERROR_LOG(Log::System, "Google Drive: creating folder %s failed (%d): %s", name.c_str(), result.code, result.body.c_str());
		return false;
	}
	*id = reader.root().getStringOr("id", "");
	return !id->empty();
}

// Everything under the root folder. With the drive.file scope we only ever see what PPSSPP made,
// so one listing of all our files is enough.
static bool ListRemote(DriveSession &session, const std::string &rootId, std::map<std::string, std::string> *folderIds, std::map<std::string, std::map<std::string, RemoteFile>> *files) {
	std::map<std::string, std::string> folderNameById;
	struct Pending {
		std::string parent;
		std::string name;
		RemoteFile file;
	};
	std::vector<Pending> pending;
	std::string pageToken;
	do {
		std::string url = std::string(kFilesUrl) + "?pageSize=1000&q=" + UrlEncode("trashed=false") +
			"&fields=" + UrlEncode("nextPageToken,files(id,name,mimeType,parents,md5Checksum,modifiedTime)");
		if (!pageToken.empty()) {
			url += "&pageToken=" + UrlEncode(pageToken);
		}
		HttpResult result = session.Call(http::RequestMethod::GET, url);
		json::JsonReader reader(result.body.c_str(), result.body.size());
		if (result.code != 200 || !reader.ok()) {
			ERROR_LOG(Log::System, "Google Drive: listing failed (%d): %s", result.code, result.body.c_str());
			return false;
		}
		json::JsonGet root = reader.root();
		pageToken = root.getStringOr("nextPageToken", "");
		const JsonNode *list = root.getArray("files");
		if (!list) {
			continue;
		}
		for (const JsonNode *node : list->value) {
			json::JsonGet file = node->value;
			std::string id = file.getStringOr("id", "");
			std::string name = file.getStringOr("name", "");
			std::string parent;
			const JsonNode *parents = file.getArray("parents");
			if (parents) {
				for (const JsonNode *p : parents->value) {
					if (p->value.getTag() == JSON_STRING) {
						parent = p->value.toString();
						break;
					}
				}
			}
			if (id.empty() || !IsSafeName(name)) {
				continue;
			}
			if (std::string(file.getStringOr("mimeType", "")) == kFolderMime) {
				if (parent == rootId) {
					folderNameById[id] = name;
					(*folderIds)[name] = id;
				}
			} else {
				Pending entry;
				entry.parent = parent;
				entry.name = name;
				entry.file.id = id;
				entry.file.md5 = file.getStringOr("md5Checksum", "");
				entry.file.mtime = ParseRfc3339(file.getStringOr("modifiedTime", ""));
				pending.push_back(entry);
			}
		}
	} while (!pageToken.empty() && !session.Cancelled());
	for (const Pending &entry : pending) {
		auto folder = folderNameById.find(entry.parent);
		if (folder != folderNameById.end()) {
			(*files)[folder->second][entry.name] = entry.file;
		}
	}
	return !session.Cancelled();
}

static bool UploadFile(DriveSession &session, const std::string &folderId, const std::string &name, const std::string &existingId, const std::string &data, int64_t mtime, RemoteFile *out) {
	const std::string boundary = "ppsspp-gdrive-boundary-5e2a";
	std::string metadata = existingId.empty()
		? "{\"name\":\"" + JsonEscape(name) + "\",\"parents\":[\"" + folderId + "\"],\"modifiedTime\":\"" + FormatRfc3339(mtime) + "\"}"
		: "{\"modifiedTime\":\"" + FormatRfc3339(mtime) + "\"}";
	std::string body = "--" + boundary + "\r\nContent-Type: application/json; charset=UTF-8\r\n\r\n" + metadata +
		"\r\n--" + boundary + "\r\nContent-Type: application/octet-stream\r\n\r\n" + data + "\r\n--" + boundary + "--\r\n";
	std::string url = std::string(kUploadUrl) + (existingId.empty() ? "" : "/" + existingId) + "?uploadType=multipart&fields=" + UrlEncode("id,md5Checksum,modifiedTime");
	HttpResult result = session.Call(http::RequestMethod::POST, url, body, "multipart/related; boundary=" + boundary, !existingId.empty());
	json::JsonReader reader(result.body.c_str(), result.body.size());
	if (result.code != 200 || !reader.ok()) {
		ERROR_LOG(Log::System, "Google Drive: upload of %s failed (%d): %s", name.c_str(), result.code, result.body.c_str());
		return false;
	}
	out->id = reader.root().getStringOr("id", existingId.c_str());
	out->md5 = reader.root().getStringOr("md5Checksum", "");
	out->mtime = mtime;
	return true;
}

static bool TrashFile(DriveSession &session, const std::string &id) {
	HttpResult result = session.Call(http::RequestMethod::POST, std::string(kFilesUrl) + "/" + id + "?fields=id", "{\"trashed\":true}", "application/json; charset=UTF-8", true);
	return result.code == 200;
}

// ----- Local side -----

static std::vector<std::string> ListLocalFolders() {
	std::vector<std::string> names;
	std::vector<File::FileInfo> entries;
	File::GetFilesInDir(GetSysDirectory(DIRECTORY_SAVEDATA), &entries);
	for (const File::FileInfo &entry : entries) {
		if (entry.isDirectory && IsSafeName(entry.name)) {
			names.push_back(entry.name);
		}
	}
	return names;
}

static bool ReadLocalFolder(const std::string &folder, std::map<std::string, LocalFile> *files, std::map<std::string, std::string> *contents) {
	std::vector<File::FileInfo> entries;
	File::GetFilesInDir(GetSysDirectory(DIRECTORY_SAVEDATA) / folder, &entries);
	for (const File::FileInfo &entry : entries) {
		// Game saves are flat; anything else in there isn't the game's.
		if (entry.isDirectory || !IsSafeName(entry.name) || entry.size > kMaxFileSize) {
			continue;
		}
		std::string data;
		if (!File::ReadBinaryFileToString(entry.fullName, &data)) {
			WARN_LOG(Log::System, "Google Drive: couldn't read %s", entry.fullName.c_str());
			return false;
		}
		LocalFile file;
		file.path = entry.fullName;
		file.md5 = Md5Hex(data);
		file.mtime = (int64_t)entry.mtime;
		(*files)[entry.name] = file;
		(*contents)[entry.name] = std::move(data);
	}
	return true;
}

static std::string BackupStamp() {
	time_t now = time(nullptr);
	std::string iso = FormatRfc3339((int64_t)now);
	// 2024-05-01T12:34:56.000Z -> 20240501_123456
	std::string out;
	for (size_t i = 0; i < 19 && i < iso.size(); i++) {
		char c = iso[i];
		if (c == 'T') {
			out.push_back('_');
		} else if (c != '-' && c != ':') {
			out.push_back(c);
		}
	}
	return out;
}

// Copies the local save away before the cloud's copy replaces it.
static void BackUpLocalFolder(const std::string &folder, const std::map<std::string, std::string> &contents) {
	if (contents.empty()) {
		return;
	}
	Path dir = GetSysDirectory(DIRECTORY_SAVEDATA).NavigateUp() / "SAVEDATA_BACKUP" / (folder + "_" + BackupStamp());
	File::CreateFullPath(dir);
	for (const auto &file : contents) {
		File::WriteDataToFile(false, file.second.data(), file.second.size(), dir / file.first);
	}
	INFO_LOG(Log::System, "Google Drive: backed up %s to %s", folder.c_str(), dir.c_str());
}

// Writes next to the target, then swaps it in, so the game never sees half a file.
static bool WriteFileAtomically(const Path &target, const std::string &data) {
	Path tmp = target.WithExtraExtension(".tmp");
	if (!File::WriteDataToFile(false, data.data(), data.size(), tmp)) {
		return false;
	}
	if (File::Exists(target)) {
		File::Delete(target, true);
	}
	return File::Rename(tmp, target);
}

// ----- One sync run -----

static bool FolderWanted(const Job &job, const std::string &folder) {
	switch (job.kind) {
	case Job::Kind::All: return true;
	case Job::Kind::Game: return startsWith(folder, job.arg);
	case Job::Kind::Folder: return folder == job.arg;
	}
	return false;
}

static void CountTransfer(bool upload) {
	std::lock_guard<std::mutex> guard(g_mutex);
	if (upload) {
		g_status.uploaded++;
	} else {
		g_status.downloaded++;
	}
}

static bool SyncFolder(DriveSession &session, const std::string &rootId, const std::string &folder, std::map<std::string, std::string> &folderIds,
	const std::map<std::string, RemoteFile> &remoteFiles, std::map<std::string, FileHashes> &state) {
	std::map<std::string, LocalFile> localFiles;
	std::map<std::string, std::string> contents;
	if (!ReadLocalFolder(folder, &localFiles, &contents)) {
		return false;
	}

	FileHashes local, remote;
	int64_t localNewest = 0, remoteNewest = 0;
	for (const auto &file : localFiles) {
		local[file.first] = file.second.md5;
		localNewest = std::max(localNewest, file.second.mtime);
	}
	for (const auto &file : remoteFiles) {
		remote[file.first] = file.second.md5;
		remoteNewest = std::max(remoteNewest, file.second.mtime);
	}

	Direction direction = Decide(local, localNewest, remote, remoteNewest, state[folder]);
	if (direction == Direction::None) {
		state[folder] = local;
		return true;
	}

	if (direction == Direction::Upload) {
		std::string folderId = folderIds[folder];
		if (folderId.empty()) {
			if (!CreateFolder(session, rootId, folder, &folderId)) {
				return false;
			}
			folderIds[folder] = folderId;
		}
		for (const auto &file : localFiles) {
			if (session.Cancelled()) {
				return false;
			}
			auto existing = remoteFiles.find(file.first);
			if (existing != remoteFiles.end() && existing->second.md5 == file.second.md5) {
				continue;  // Same contents already up there.
			}
			RemoteFile uploaded;
			if (!UploadFile(session, folderId, file.first, existing != remoteFiles.end() ? existing->second.id : "", contents[file.first], file.second.mtime, &uploaded)) {
				return false;
			}
			CountTransfer(true);
		}
		// The local folder is the whole save: files it no longer has go (to the Drive trash).
		for (const auto &file : remoteFiles) {
			if (localFiles.find(file.first) == localFiles.end()) {
				TrashFile(session, file.second.id);
			}
		}
		state[folder] = local;
		INFO_LOG(Log::System, "Google Drive: uploaded %s", folder.c_str());
		return true;
	}

	// Download: fetch everything first, so a failure halfway leaves the local save as it was.
	std::map<std::string, std::string> downloaded;
	for (const auto &file : remoteFiles) {
		if (session.Cancelled()) {
			return false;
		}
		auto existing = localFiles.find(file.first);
		if (existing != localFiles.end() && existing->second.md5 == file.second.md5) {
			continue;
		}
		HttpResult result = session.Call(http::RequestMethod::GET, std::string(kFilesUrl) + "/" + file.second.id + "?alt=media");
		if (result.code != 200 || (!file.second.md5.empty() && Md5Hex(result.body) != file.second.md5)) {
			ERROR_LOG(Log::System, "Google Drive: download of %s/%s failed (%d)", folder.c_str(), file.first.c_str(), result.code);
			return false;
		}
		downloaded[file.first] = std::move(result.body);
	}

	BackUpLocalFolder(folder, contents);
	Path dir = GetSysDirectory(DIRECTORY_SAVEDATA) / folder;
	File::CreateFullPath(dir);
	for (const auto &file : downloaded) {
		if (!WriteFileAtomically(dir / file.first, file.second)) {
			ERROR_LOG(Log::System, "Google Drive: couldn't write %s/%s", folder.c_str(), file.first.c_str());
			return false;
		}
		CountTransfer(false);
	}
	for (const auto &file : localFiles) {
		if (remoteFiles.find(file.first) == remoteFiles.end()) {
			File::Delete(file.second.path, true);
		}
	}
	state[folder] = remote;
	INFO_LOG(Log::System, "Google Drive: downloaded %s", folder.c_str());
	return true;
}

static void RunJob(const Job &job) {
	DriveSession session(*job.cancel);
	SetPhase(Phase::Syncing);

	std::string error;
	if (!session.Connect(&error)) {
		SetPhase(Phase::Failed, error);
		return;
	}
	std::string rootId;
	if (!FindOrCreateRoot(session, &rootId)) {
		SetPhase(Phase::Failed, session.Cancelled() ? "Cancelled" : "Couldn't reach Google Drive");
		return;
	}
	std::map<std::string, std::string> folderIds;
	std::map<std::string, std::map<std::string, RemoteFile>> remote;
	if (!ListRemote(session, rootId, &folderIds, &remote)) {
		SetPhase(Phase::Failed, session.Cancelled() ? "Cancelled" : "Couldn't read the saves on Google Drive");
		return;
	}

	std::set<std::string> folders;
	for (const std::string &name : ListLocalFolders()) {
		if (FolderWanted(job, name)) {
			folders.insert(name);
		}
	}
	for (const auto &entry : folderIds) {
		if (FolderWanted(job, entry.first)) {
			folders.insert(entry.first);
		}
	}

	std::map<std::string, FileHashes> state = LoadState();
	bool ok = true;
	for (const std::string &folder : folders) {
		if (session.Cancelled()) {
			ok = false;
			break;
		}
		static const std::map<std::string, RemoteFile> noFiles;
		auto remoteFolder = remote.find(folder);
		if (!SyncFolder(session, rootId, folder, folderIds, remoteFolder != remote.end() ? remoteFolder->second : noFiles, state)) {
			ok = false;
			if (session.Cancelled()) {
				break;
			}
		}
	}
	SaveState(state);
	if (!ok) {
		SetPhase(Phase::Failed, session.Cancelled() ? "Cancelled" : "Some saves couldn't be synced");
		return;
	}
	SetPhase(Phase::Done);
}

// ----- The worker -----

static void WorkerThread() {
	SetCurrentThreadName("GDriveSync");
	std::unique_lock<std::mutex> lock(g_mutex);
	while (!g_quit) {
		// Saves the game wrote, once they've settled.
		double now = time_now_d();
		double nextDirty = 0.0;
		for (auto it = g_dirty.begin(); it != g_dirty.end();) {
			if (now - it->second >= kSaveSettleSeconds) {
				Job job;
				job.kind = Job::Kind::Folder;
				job.arg = it->first;
				g_jobs.push_back(job);
				it = g_dirty.erase(it);
			} else {
				double due = it->second + kSaveSettleSeconds;
				nextDirty = nextDirty == 0.0 ? due : std::min(nextDirty, due);
				++it;
			}
		}

		if (g_jobs.empty()) {
			if (nextDirty != 0.0) {
				g_cond.wait_for(lock, std::chrono::milliseconds((int)((nextDirty - now) * 1000.0) + 10));
			} else {
				g_cond.wait(lock);
			}
			continue;
		}

		Job job = g_jobs.front();
		g_jobs.pop_front();
		if (!job.cancel) {
			job.cancel = std::make_shared<std::atomic<bool>>(false);
		}
		g_busy = true;
		lock.unlock();
		if (IsActive()) {
			RunJob(job);
		}
		lock.lock();
		g_busy = false;
		if (job.done) {
			*job.done = true;
		}
	}
}

// Call with g_mutex held.
static void StartWorkerLocked() {
	if (!g_thread.joinable()) {
		g_quit = false;
		g_shutdownCancel = false;
		g_thread = std::thread(&WorkerThread);
	}
	g_cond.notify_one();
}

static void Enqueue(Job job) {
	std::lock_guard<std::mutex> guard(g_mutex);
	g_jobs.push_back(std::move(job));
	StartWorkerLocked();
}

void SyncAllNow() {
	if (!IsActive()) {
		return;
	}
	Job job;
	job.kind = Job::Kind::All;
	Enqueue(job);
}

void SyncGameBeforeBoot(const std::string &gameID, double timeoutSeconds) {
	if (!IsActive() || gameID.empty()) {
		return;
	}
	Job job;
	job.kind = Job::Kind::Game;
	job.arg = gameID;
	job.done = std::make_shared<std::atomic<bool>>(false);
	job.cancel = std::make_shared<std::atomic<bool>>(false);
	auto done = job.done;
	auto cancel = job.cancel;
	Enqueue(job);
	double deadline = time_now_d() + timeoutSeconds;
	while (!*done && time_now_d() < deadline) {
		sleep_ms(50, "gdrive-boot");
	}
	if (!*done) {
		// Don't let a slow network write saves under a game that's already running.
		WARN_LOG(Log::System, "Google Drive: sync of %s didn't finish in time, skipping it", gameID.c_str());
		*cancel = true;
	}
}

void NotifySaved(const std::string &folderName) {
	if (!IsActive() || !IsSafeName(folderName)) {
		return;
	}
	std::lock_guard<std::mutex> guard(g_mutex);
	g_dirty[folderName] = time_now_d();
	StartWorkerLocked();
}

void NotifyGameExit(const std::string &gameID) {
	if (!IsActive() || gameID.empty()) {
		return;
	}
	{
		// Whatever the game saved goes up with the exit sync, not on its own afterwards.
		std::lock_guard<std::mutex> guard(g_mutex);
		for (auto it = g_dirty.begin(); it != g_dirty.end();) {
			it = startsWith(it->first, gameID) ? g_dirty.erase(it) : std::next(it);
		}
	}
	Job job;
	job.kind = Job::Kind::Game;
	job.arg = gameID;
	Enqueue(job);
}

void Shutdown() {
	// Give the uploads of a game just closed (and saves still settling) a few seconds to finish.
	{
		std::lock_guard<std::mutex> guard(g_mutex);
		if (g_thread.joinable()) {
			for (const auto &dirty : g_dirty) {
				Job job;
				job.kind = Job::Kind::Folder;
				job.arg = dirty.first;
				g_jobs.push_back(job);
			}
			g_dirty.clear();
			g_cond.notify_one();
		}
	}
	double deadline = time_now_d() + 10.0;
	while (time_now_d() < deadline) {
		{
			std::lock_guard<std::mutex> guard(g_mutex);
			if (!g_thread.joinable() || (g_jobs.empty() && !g_busy)) {
				break;
			}
		}
		sleep_ms(50, "gdrive-shutdown");
	}
	{
		std::lock_guard<std::mutex> guard(g_mutex);
		g_quit = true;
		g_shutdownCancel = true;
		g_jobs.clear();
		g_cond.notify_one();
	}
	if (g_thread.joinable()) {
		g_thread.join();
	}
	GoogleDriveAuth::Shutdown();
}

}  // namespace GoogleDriveSync
