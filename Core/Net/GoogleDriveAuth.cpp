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

#include <cctype>
#include <cstring>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include "Common/Net/SocketCompat.h"
#include "Common/Crypto/sha256.h"
#include "Common/Data/Encoding/Base64.h"
#include "Common/Data/Format/JSONReader.h"
#include "Common/Data/Format/JSONWriter.h"
#include "Common/File/FileUtil.h"
#include "Common/Log.h"
#include "Common/Net/HTTPRequest.h"
#include "Common/StringUtils.h"
#include "Common/System/Request.h"
#include "Common/System/System.h"
#include "Common/Thread/ThreadUtil.h"
#include "Common/TimeUtil.h"
#include "Core/Config.h"
#include "Core/Net/GoogleDriveAuth.h"
#include "Core/Net/GoogleDriveConfig.h"
#include "Core/System.h"

namespace GoogleDriveAuth {

static const char *const kAuthUrl = "https://accounts.google.com/o/oauth2/v2/auth";
static const char *const kTokenUrl = "https://oauth2.googleapis.com/token";
static const char *const kRevokeUrl = "https://oauth2.googleapis.com/revoke";
static const char *const kAboutUrl = "https://www.googleapis.com/drive/v3/about?fields=user(emailAddress,displayName)";
// How long the sign-in page may stay open before we stop listening.
static const double kSignInTimeout = 300.0;

static std::mutex g_mutex;
static State g_state = State::SignedOut;
static bool g_loaded = false;
static std::string g_refreshToken;
static std::string g_account;
static std::string g_accessToken;
static double g_accessExpires = 0.0;
static std::string g_error;

static std::thread g_thread;
static std::atomic<bool> g_cancel{ false };

static Path TokenPath() {
	return GetSysDirectory(DIRECTORY_SYSTEM) / "ppsspp_gdrive.json";
}

std::string UrlEncode(std::string_view text) {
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

static int HexValue(char c) {
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

std::string UrlDecode(std::string_view text) {
	std::string out;
	for (size_t i = 0; i < text.size(); i++) {
		if (text[i] == '+') {
			out.push_back(' ');
		} else if (text[i] == '%' && i + 2 < text.size() && HexValue(text[i + 1]) >= 0 && HexValue(text[i + 2]) >= 0) {
			out.push_back((char)(HexValue(text[i + 1]) * 16 + HexValue(text[i + 2])));
			i += 2;
		} else {
			out.push_back(text[i]);
		}
	}
	return out;
}

std::string Base64Url(const uint8_t *data, size_t size) {
	std::string text = Base64Encode(data, size);
	std::string out;
	for (char c : text) {
		if (c == '+') {
			out.push_back('-');
		} else if (c == '/') {
			out.push_back('_');
		} else if (c != '=') {
			out.push_back(c);
		}
	}
	return out;
}

std::string MakeCodeChallenge(std::string_view verifier) {
	sha256_context ctx;
	uint8_t digest[32];
	sha256_starts(&ctx);
	sha256_update(&ctx, (const uint8_t *)verifier.data(), (uint32_t)verifier.size());
	sha256_finish(&ctx, digest);
	return Base64Url(digest, sizeof(digest));
}

std::string QueryParam(std::string_view requestLine, std::string_view name) {
	size_t start = requestLine.find('?');
	if (start == std::string_view::npos) {
		return "";
	}
	size_t end = requestLine.find(' ', start);
	std::string_view query = requestLine.substr(start + 1, end == std::string_view::npos ? std::string_view::npos : end - start - 1);
	while (!query.empty()) {
		size_t amp = query.find('&');
		std::string_view pair = query.substr(0, amp);
		size_t eq = pair.find('=');
		if (eq != std::string_view::npos && pair.substr(0, eq) == name) {
			return UrlDecode(pair.substr(eq + 1));
		}
		if (amp == std::string_view::npos) {
			break;
		}
		query = query.substr(amp + 1);
	}
	return "";
}

static std::string RandomToken(size_t bytes) {
	std::random_device rd;
	std::vector<uint8_t> data(bytes);
	for (uint8_t &b : data) {
		b = (uint8_t)(rd() & 0xFF);
	}
	return Base64Url(data.data(), data.size());
}

struct HttpResult {
	int code = 0;
	std::string body;
	std::string error;  // Why, when code is negative.
};

static HttpResult PostForm(const std::string &url, const std::string &form, const std::atomic<bool> &cancel) {
	HttpResult result;
	std::shared_ptr<http::Request> request = http::CreateStandaloneRequest(http::RequestMethod::POST, url, form, "application/x-www-form-urlencoded", "gdrive-auth");
	if (!request) {
		result.code = -1;
		return result;
	}
	request->Start();
	while (!request->Done()) {
		if (cancel) {
			request->Cancel();
		}
		sleep_ms(20, "gdrive-auth");
	}
	request->Join();
	result.code = request->ResultCode();
	result.error = request->ErrorText();
	request->buffer().TakeAll(&result.body);
	return result;
}

static HttpResult Get(const std::string &url, const std::string &accessToken, const std::atomic<bool> &cancel) {
	HttpResult result;
	std::shared_ptr<http::Request> request = http::CreateStandaloneRequest(http::RequestMethod::GET, url, "", "", "gdrive-auth");
	if (!request) {
		result.code = -1;
		return result;
	}
	request->AddHeader("Authorization", "Bearer " + accessToken);
	request->Start();
	while (!request->Done()) {
		if (cancel) {
			request->Cancel();
		}
		sleep_ms(20, "gdrive-auth");
	}
	request->Join();
	result.code = request->ResultCode();
	result.error = request->ErrorText();
	request->buffer().TakeAll(&result.body);
	return result;
}

// Call with g_mutex held.
static void LoadLocked() {
	if (g_loaded) {
		return;
	}
	g_loaded = true;
	std::string text;
	if (!File::ReadTextFileToString(TokenPath(), &text)) {
		return;
	}
	json::JsonReader reader(text.c_str(), text.size());
	if (!reader.ok()) {
		return;
	}
	g_refreshToken = reader.root().getStringOr("refresh_token", "");
	g_account = reader.root().getStringOr("account", "");
	if (!g_refreshToken.empty()) {
		g_state = State::SignedIn;
	}
}

static void SaveTokens(const std::string &refreshToken, const std::string &account) {
	json::JsonWriter writer;
	writer.begin();
	writer.writeString("refresh_token", refreshToken);
	writer.writeString("account", account);
	writer.end();
	File::CreateFullPath(GetSysDirectory(DIRECTORY_SYSTEM));
	if (!File::WriteStringToFile(true, writer.str(), TokenPath())) {
		ERROR_LOG(Log::System, "Google Drive: couldn't save the sign-in to %s", TokenPath().c_str());
	}
}

State GetState() {
	if (!GoogleDriveConfig::IsConfigured()) {
		return State::NotConfigured;
	}
	std::lock_guard<std::mutex> guard(g_mutex);
	LoadLocked();
	return g_state;
}

std::string AccountName() {
	std::lock_guard<std::mutex> guard(g_mutex);
	LoadLocked();
	return g_state == State::SignedIn ? g_account : std::string();
}

std::string LastError() {
	std::lock_guard<std::mutex> guard(g_mutex);
	return g_error;
}

static void SetError(State state, const std::string &error) {
	std::lock_guard<std::mutex> guard(g_mutex);
	g_state = state;
	g_error = error;
}

static void StopThread() {
	g_cancel = true;
	if (g_thread.joinable()) {
		g_thread.join();
	}
	g_cancel = false;
}

static const char kSuccessPage[] =
	"<!DOCTYPE html><html><head><meta charset=\"utf-8\"><title>PPSSPP</title>"
	"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
	"<style>body{background:#16181d;color:#e8eaf0;font-family:sans-serif;display:flex;align-items:center;"
	"justify-content:center;height:100vh;margin:0;text-align:center}h1{font-size:1.4em;font-weight:600}"
	"p{color:#9aa1b0}</style></head><body><div><h1>Conta Google conectada ao PPSSPP!</h1>"
	"<p>Voc\xC3\xAA j\xC3\xA1 pode fechar esta aba. / Google account connected to PPSSPP. You can close this tab.</p>"
	"</div></body></html>";

static const char kFailurePageStart[] =
	"<!DOCTYPE html><html><head><meta charset=\"utf-8\"><title>PPSSPP</title>"
	"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
	"<style>body{background:#16181d;color:#e8eaf0;font-family:sans-serif;display:flex;align-items:center;"
	"justify-content:center;height:100vh;margin:0;text-align:center}pre{color:#9aa1b0;white-space:pre-wrap;"
	"word-break:break-all;text-align:left;max-width:90vw}</style></head><body><div>"
	"<h1>N\xC3\xA3o foi poss\xC3\xADvel conectar a conta Google.</h1><p>Couldn't connect the Google account. Go back to PPSSPP and try again.</p><pre>";
static const char kFailurePageEnd[] = "</pre></div></body></html>";

static void SendPage(SOCKET fd, std::string_view page) {
	std::string response = StringFromFormat("HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: %d\r\nConnection: close\r\n\r\n", (int)page.size());
	response += page;
	send(fd, response.data(), (int)response.size(), MSG_NOSIGNAL);
}

// The failure page, with what went wrong (Google's error reply, say) so a screenshot of it says why.
static void SendFailurePage(SOCKET fd, std::string_view detail) {
	std::string page = kFailurePageStart;
	for (char c : detail.substr(0, 2000)) {
		switch (c) {
		case '<': page += "&lt;"; break;
		case '>': page += "&gt;"; break;
		case '&': page += "&amp;"; break;
		default: page.push_back(c); break;
		}
	}
	page += kFailurePageEnd;
	SendPage(fd, page);
}

// Waits for the browser to come back to us, and returns the first line of its request.
static bool WaitForRedirect(SOCKET listener, std::string *requestLine, SOCKET *client) {
	double deadline = time_now_d() + kSignInTimeout;
	while (!g_cancel && time_now_d() < deadline) {
		fd_set readSet;
		FD_ZERO(&readSet);
		FD_SET(listener, &readSet);
		timeval tv{ 0, 250 * 1000 };
		int ready = select((int)listener + 1, &readSet, nullptr, nullptr, &tv);
		if (ready < 0) {
			return false;
		}
		if (ready == 0) {
			continue;
		}
		SOCKET fd = accept(listener, nullptr, nullptr);
		if (fd == INVALID_SOCKET) {
			continue;
		}
		// Read the request headers (we only need the first line).
		std::string request;
		double readDeadline = time_now_d() + 5.0;
		while (request.find("\r\n") == std::string::npos && request.size() < 16384 && time_now_d() < readDeadline && !g_cancel) {
			fd_set clientSet;
			FD_ZERO(&clientSet);
			FD_SET(fd, &clientSet);
			timeval ctv{ 0, 250 * 1000 };
			if (select((int)fd + 1, &clientSet, nullptr, nullptr, &ctv) <= 0) {
				continue;
			}
			char buf[2048];
			int n = recv(fd, buf, sizeof(buf), 0);
			if (n <= 0) {
				break;
			}
			request.append(buf, n);
		}
		size_t lineEnd = request.find("\r\n");
		std::string line = request.substr(0, lineEnd);
		// Browsers also ask for /favicon.ico and the like. Only the redirect carries state.
		if (line.find("state=") == std::string::npos) {
			const char notFound[] = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
			send(fd, notFound, (int)strlen(notFound), MSG_NOSIGNAL);
			closesocket(fd);
			continue;
		}
		*requestLine = line;
		*client = fd;
		return true;
	}
	return false;
}

static std::string FetchAccountName(const std::string &accessToken) {
	HttpResult result = Get(kAboutUrl, accessToken, g_cancel);
	json::JsonReader reader(result.body.c_str(), result.body.size());
	if (result.code != 200 || !reader.ok()) {
		return "";
	}
	json::JsonGet user = reader.root().getDict("user");
	std::string email = user.getStringOr("emailAddress", "");
	return email.empty() ? std::string(user.getStringOr("displayName", "")) : email;
}

static void SignInSteps(SOCKET listener, const std::string &redirectUri, const std::string &verifier, const std::string &state) {
	std::string requestLine;
	SOCKET client = INVALID_SOCKET;
	bool gotRedirect = WaitForRedirect(listener, &requestLine, &client);
	closesocket(listener);
	if (!gotRedirect) {
		SetError(State::SignedOut, g_cancel ? "" : "Sign-in timed out");
		return;
	}

	std::string code = QueryParam(requestLine, "code");
	std::string returnedState = QueryParam(requestLine, "state");
	if (code.empty() || returnedState != state) {
		std::string error = QueryParam(requestLine, "error");
		std::string detail = !error.empty() ? "error=" + error : (code.empty() ? "No code in the redirect" : "The state didn't match");
		ERROR_LOG(Log::System, "Google Drive: sign-in redirect failed: %s", detail.c_str());
		SendFailurePage(client, detail);
		closesocket(client);
		SetError(State::SignedOut, error == "access_denied" ? "Sign-in was declined" : "Sign-in failed");
		return;
	}

	std::string form = "code=" + UrlEncode(code) +
		"&client_id=" + UrlEncode(GOOGLE_CLIENT_ID_DESKTOP) +
		"&client_secret=" + UrlEncode(GOOGLE_CLIENT_SECRET_DESKTOP) +
		"&redirect_uri=" + UrlEncode(redirectUri) +
		"&code_verifier=" + UrlEncode(verifier) +
		"&grant_type=authorization_code";
	// A failure to connect at all (a negative code) is retried for a while: Android can hold back the
	// network of an app that's in the background, which PPSSPP is while the browser is in front.
	// The browser waits for the answer meanwhile, and the code stays good for a few minutes.
	HttpResult result;
	const double retryUntil = time_now_d() + 90.0;
	while (true) {
		result = PostForm(kTokenUrl, form, g_cancel);
		if (result.code >= 0 || g_cancel || time_now_d() >= retryUntil) {
			break;
		}
		WARN_LOG(Log::System, "Google Drive: token request couldn't connect (%s), retrying", result.error.c_str());
		sleep_ms(2000, "gdrive-auth-retry");
	}
	json::JsonReader reader(result.body.c_str(), result.body.size());
	std::string refreshToken = reader.ok() ? reader.root().getStringOr("refresh_token", "") : "";
	std::string accessToken = reader.ok() ? reader.root().getStringOr("access_token", "") : "";
	if (result.code != 200 || refreshToken.empty() || accessToken.empty()) {
		ERROR_LOG(Log::System, "Google Drive: token exchange failed (%d): %s%s", result.code, result.error.c_str(), result.body.c_str());
		SendFailurePage(client, StringFromFormat("Token exchange: HTTP %d\n", result.code) + result.error + result.body);
		closesocket(client);
		SetError(State::SignedOut, "Sign-in failed");
		return;
	}
	SendPage(client, kSuccessPage);
	closesocket(client);

	int expiresIn = reader.root().getInt("expires_in", 3600);
	std::string account = FetchAccountName(accessToken);
	SaveTokens(refreshToken, account);
	std::lock_guard<std::mutex> guard(g_mutex);
	g_refreshToken = refreshToken;
	g_account = account;
	g_accessToken = accessToken;
	g_accessExpires = time_now_d() + expiresIn - 60;
	g_state = State::SignedIn;
	g_error.clear();
	INFO_LOG(Log::System, "Google Drive: signed in");
}

static void SignInThread(SOCKET listener, std::string redirectUri, std::string verifier, std::string state) {
	SetCurrentThreadName("GDriveSignIn");
	SignInSteps(listener, redirectUri, verifier, state);
	System_SetBackgroundTaskActive(false);
}

void StartSignIn() {
	if (!GoogleDriveConfig::IsConfigured()) {
		return;
	}
	StopThread();

	SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (listener == INVALID_SOCKET) {
		SetError(State::SignedOut, "Sign-in failed");
		return;
	}
	sockaddr_in addr{};
	addr.sin_family = AF_INET;
	addr.sin_port = 0;  // Any free port.
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t addrLen = sizeof(addr);
	if (bind(listener, (sockaddr *)&addr, sizeof(addr)) != 0 || listen(listener, 4) != 0 || getsockname(listener, (sockaddr *)&addr, &addrLen) != 0) {
		closesocket(listener);
		SetError(State::SignedOut, "Sign-in failed");
		return;
	}
	const std::string redirectUri = StringFromFormat("http://127.0.0.1:%d", (int)ntohs(addr.sin_port));
	const std::string verifier = RandomToken(48);
	const std::string state = RandomToken(16);
	const std::string url = std::string(kAuthUrl) +
		"?client_id=" + UrlEncode(GOOGLE_CLIENT_ID_DESKTOP) +
		"&redirect_uri=" + UrlEncode(redirectUri) +
		"&response_type=code" +
		"&scope=" + UrlEncode(GOOGLE_DRIVE_SCOPE) +
		"&code_challenge=" + MakeCodeChallenge(verifier) +
		"&code_challenge_method=S256" +
		"&access_type=offline" +
		// Without consent, Google only hands out a refresh token the first time.
		"&prompt=consent" +
		"&state=" + state;

	SetError(State::WaitingForBrowser, "");
	// Keeps us alive and online while the browser is in front (Android). Before the browser opens,
	// since Android won't start it once we're in the background.
	System_SetBackgroundTaskActive(true, "Esperando o login do Google / Waiting for the Google sign-in");
	g_thread = std::thread(&SignInThread, listener, redirectUri, verifier, state);
	System_LaunchUrl(LaunchUrlType::BROWSER_URL, url);
}

void CancelSignIn() {
	StopThread();
	std::lock_guard<std::mutex> guard(g_mutex);
	if (g_state == State::WaitingForBrowser) {
		g_state = g_refreshToken.empty() ? State::SignedOut : State::SignedIn;
	}
}

void SignOut() {
	StopThread();
	std::string refreshToken;
	{
		std::lock_guard<std::mutex> guard(g_mutex);
		LoadLocked();
		refreshToken = g_refreshToken;
		g_refreshToken.clear();
		g_account.clear();
		g_accessToken.clear();
		g_accessExpires = 0.0;
		g_state = State::SignedOut;
		g_error.clear();
	}
	File::Delete(TokenPath(), true);
	if (!refreshToken.empty()) {
		// Revoking also drops PPSSPP from the account's list of connected apps.
		g_thread = std::thread([refreshToken]() {
			SetCurrentThreadName("GDriveRevoke");
			PostForm(kRevokeUrl, "token=" + UrlEncode(refreshToken), g_cancel);
		});
	}
}

bool GetAccessToken(std::string *token, std::string *error, const std::atomic<bool> &cancel) {
	std::string refreshToken;
	{
		std::lock_guard<std::mutex> guard(g_mutex);
		LoadLocked();
		if (!g_accessToken.empty() && time_now_d() < g_accessExpires) {
			*token = g_accessToken;
			return true;
		}
		refreshToken = g_refreshToken;
	}
	if (refreshToken.empty()) {
		*error = "Connect your Google account first";
		return false;
	}
	std::string form = "client_id=" + UrlEncode(GOOGLE_CLIENT_ID_DESKTOP) +
		"&client_secret=" + UrlEncode(GOOGLE_CLIENT_SECRET_DESKTOP) +
		"&refresh_token=" + UrlEncode(refreshToken) +
		"&grant_type=refresh_token";
	HttpResult result = PostForm(kTokenUrl, form, cancel);
	json::JsonReader reader(result.body.c_str(), result.body.size());
	if (result.code == 200 && reader.ok()) {
		std::string accessToken = reader.root().getStringOr("access_token", "");
		if (!accessToken.empty()) {
			std::lock_guard<std::mutex> guard(g_mutex);
			g_accessToken = accessToken;
			g_accessExpires = time_now_d() + reader.root().getInt("expires_in", 3600) - 60;
			*token = accessToken;
			return true;
		}
	}
	if (reader.ok() && std::string(reader.root().getStringOr("error", "")) == "invalid_grant") {
		// Revoked by the user, or (in a project still in testing) a week old.
		File::Delete(TokenPath(), true);
		std::lock_guard<std::mutex> guard(g_mutex);
		g_refreshToken.clear();
		g_account.clear();
		g_accessToken.clear();
		g_state = State::SignedOut;
		g_error = "Google disconnected your account. Connect it again";
		*error = g_error;
		return false;
	}
	ERROR_LOG(Log::System, "Google Drive: token refresh failed (%d): %s", result.code, result.body.c_str());
	*error = cancel ? "Cancelled" : "Couldn't reach Google";
	return false;
}

void InvalidateAccessToken() {
	std::lock_guard<std::mutex> guard(g_mutex);
	g_accessToken.clear();
	g_accessExpires = 0.0;
}

void Shutdown() {
	StopThread();
}

}  // namespace GoogleDriveAuth
