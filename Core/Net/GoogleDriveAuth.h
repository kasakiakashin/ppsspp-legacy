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

#include <atomic>
#include <string>
#include <string_view>

// Signing in to Google for Drive SAVEDATA sync: OAuth 2.0 with PKCE (S256) and a loopback redirect.
// StartSignIn() opens Google's sign-in page in the system browser, and a one-off HTTP server on
// 127.0.0.1 picks up the code Google sends back. The refresh token and the account's address are
// kept in PSP/SYSTEM/ppsspp_gdrive.json, and access tokens are renewed from it when they run out.
namespace GoogleDriveAuth {

enum class State {
	NotConfigured,     // GoogleDriveConfig.h still has the placeholder client.
	SignedOut,
	WaitingForBrowser, // The sign-in page is open; waiting for Google to send the user back.
	SignedIn,
};

State GetState();
// The signed-in account's email address (or name), empty when signed out.
std::string AccountName();
// The last sign-in error, in English (for translation in the SYSTEM category). Empty if none.
std::string LastError();

// From the UI thread: opens the browser. Does nothing if not configured.
void StartSignIn();
void CancelSignIn();
// Forgets the tokens here and asks Google to revoke them.
void SignOut();

// Blocking, for worker threads. An access token valid for a while yet, renewed with the refresh
// token when needed. On failure, *error says why (in English).
bool GetAccessToken(std::string *token, std::string *error, const std::atomic<bool> &cancel);
// After a 401: the cached token is no good, so the next GetAccessToken() renews it.
void InvalidateAccessToken();

void Shutdown();

// Exposed for tests.
std::string MakeCodeChallenge(std::string_view verifier);
std::string Base64Url(const uint8_t *data, size_t size);
// Pulls one query parameter out of an HTTP request line like "GET /?code=abc&state=x HTTP/1.1".
std::string QueryParam(std::string_view requestLine, std::string_view name);
std::string UrlEncode(std::string_view text);
std::string UrlDecode(std::string_view text);

}  // namespace GoogleDriveAuth
