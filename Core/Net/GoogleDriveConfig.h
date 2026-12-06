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

#include <cstring>

// The Google OAuth client that Google Drive SAVEDATA sync signs in with. Fill these in once for
// your build: GOOGLE_DRIVE_SETUP.md (in the repository root) says how to get them.
//
// One "Desktop app" client serves both Windows and Android. Sign-in opens the system browser and
// Google sends the user back to a one-off server PPSSPP runs on 127.0.0.1 (the loopback flow, with
// PKCE), which works the same on a phone as on a PC.
//
// The secret of a Desktop client isn't secret: anyone can pull it out of an app they installed,
// and Google knows that. It still has to be sent with the token requests.
//
// Rather than editing this file, you can put the two defines in Core/Net/GoogleDriveConfig.local.h,
// which git ignores, so your client doesn't end up in commits. Or define them on the compiler
// command line, e.g. -DGOOGLE_CLIENT_ID_DESKTOP="\"1234-abc.apps.googleusercontent.com\"".

#if defined(__has_include)
#if __has_include("Core/Net/GoogleDriveConfig.local.h")
#include "Core/Net/GoogleDriveConfig.local.h"
#endif
#endif

#ifndef GOOGLE_CLIENT_ID_DESKTOP
#define GOOGLE_CLIENT_ID_DESKTOP "YOUR_DESKTOP_CLIENT_ID.apps.googleusercontent.com"
#endif

#ifndef GOOGLE_CLIENT_SECRET_DESKTOP
#define GOOGLE_CLIENT_SECRET_DESKTOP "YOUR_DESKTOP_CLIENT_SECRET"
#endif

// Only the files and folders PPSSPP itself created on the user's Drive. Google counts it as a
// non-sensitive scope, so the app needs no security review, and in production its tokens don't
// expire after a week as they do in a test project.
#define GOOGLE_DRIVE_SCOPE "https://www.googleapis.com/auth/drive.file"

// The folder on the user's Drive that mirrors PSP/SAVEDATA.
#define GOOGLE_DRIVE_ROOT_FOLDER "PPSSPP_Saves"

namespace GoogleDriveConfig {

// False while the values above are still the placeholders.
inline bool IsConfigured() {
	const char *id = GOOGLE_CLIENT_ID_DESKTOP;
	const char *secret = GOOGLE_CLIENT_SECRET_DESKTOP;
	return id[0] != '\0' && secret[0] != '\0' && strncmp(id, "YOUR_", 5) != 0 && strncmp(secret, "YOUR_", 5) != 0;
}

}  // namespace GoogleDriveConfig
