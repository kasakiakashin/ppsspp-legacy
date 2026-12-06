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

#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include "Common/Common.h"
#include "Common/Data/Text/I18n.h"
#include "Common/File/FileUtil.h"
#include "Common/File/Path.h"
#include "Common/StringUtils.h"
#include "Common/GPU/thin3d.h"
#include "Common/Log.h"
#include "Common/Render/ManagedTexture.h"
#include "Common/System/Display.h"
#include "Common/System/NativeApp.h"
#include "Common/System/OSD.h"
#include "Common/System/Request.h"
#include "Common/System/System.h"
#include "Common/TimeUtil.h"
#include "Common/UI/Context.h"
#include "Common/UI/Notice.h"
#include "Common/UI/PopupScreens.h"
#include "Common/UI/ScreenManager.h"
#include "Common/UI/View.h"
#include "Core/Config.h"
#include "Core/ConfigValues.h"
#include "Core/HLE/P2PTunnel.h"
#include "Core/HLE/sceUtility.h"
#include "Core/Net/GoogleDriveAuth.h"
#include "Core/Net/GoogleDriveConfig.h"
#include "Core/Net/GoogleDriveSync.h"
#include "Core/Reporting.h"
#include "Core/SaveSync.h"
#include "Core/System.h"
#include "Core/Util/PathUtil.h"
#include "Core/Util/PSARUnpack.h"
#include "UI/Background.h"
#include "UI/FirmwareScreen.h"
#include "UI/GameBootAnimation.h"
#include "UI/ImposeHome.h"
#include "UI/GameSettingsScreen.h"
#include "UI/MemStickScreen.h"
#include "UI/MiscScreens.h"
#include "UI/MiscViews.h"
#include "UI/SettingsPage.h"
#include "UI/Settings/MainSettingsPages.h"
#include "UI/Theme.h"

#if PPSSPP_PLATFORM(MAC) || PPSSPP_PLATFORM(IOS)
#include "Core/Util/DarwinFileSystemServices.h"
#endif

#if defined(_WIN32) && !PPSSPP_PLATFORM(UWP)
#pragma warning(disable:4091)  // workaround bug in VS2015 headers
#include "Windows/MainWindow.h"
#include "Windows/W32Util/ShellUtil.h"
#endif

void ReadSystemPageState(SystemPageState *state) {
	// Written back on exit, so it must be read even if the System tab is never opened.
	state->enableReports = Reporting::IsEnabled();
}

#if defined(_WIN32) && !PPSSPP_PLATFORM(UWP)
// Works out where the memstick is (installed.txt next to the exe means My Documents or a custom
// folder), and which of the two checkboxes can be changed.
void CheckMemstickInstallState(SystemPageState *state) {
	const Path &PPSSPPpath = File::GetExeDirectory();
	const Path installedFile = PPSSPPpath / "installed.txt";
	const bool myDocsExists = W32Util::UserDocumentsPath().size() != 0;

	state->installed = File::Exists(installedFile);
	state->otherinstalled = false;
	state->memstickMyDocEnabled = !PSP_IsInited();
	state->memstickOtherEnabled = false;
	if (!state->installed && myDocsExists) {
		// Disable the setting if we can't create & delete a file next to the exe.
		if (File::CreateEmptyFile(PPSSPPpath / "installedTEMP.txt")) {
			if (!(File::Delete(PPSSPPpath / "installedTEMP.txt")))
				state->memstickMyDocEnabled = false;
			else
				state->memstickOtherEnabled = !PSP_IsInited();
		} else
			state->memstickMyDocEnabled = false;
	} else {
		if (state->installed && myDocsExists) {
			FILE *testInstalled = File::OpenCFile(installedFile, "rt");
			if (testInstalled) {
				char temp[2048];
				char *tempStr = fgets(temp, sizeof(temp), testInstalled);
				// Skip UTF-8 encoding bytes if there are any. There are 3 of them.
				if (tempStr && strncmp(tempStr, "\xEF\xBB\xBF", 3) == 0) {
					tempStr += 3;
				}
				state->memstickOtherEnabled = !PSP_IsInited();
				if (tempStr && strlen(tempStr) != 0 && strcmp(tempStr, "\n") != 0) {
					state->installed = false;
					state->otherinstalled = true;
				}
				fclose(testInstalled);
			}
		} else if (!myDocsExists) {
			state->memstickMyDocEnabled = false;
		}
	}
}

static void OnMemoryStickMyDoc(SystemPageState *state) {
	const Path &PPSSPPpath = File::GetExeDirectory();
	const Path installedFile = PPSSPPpath / "installed.txt";
	state->installed = File::Exists(installedFile);
	if (state->otherinstalled) {
		File::Delete(PPSSPPpath / "installed.txt");
		File::CreateEmptyFile(PPSSPPpath / "installed.txt");
		state->otherinstalled = false;
		const std::string myDocsPath = W32Util::UserDocumentsPath() + "/PPSSPP/";
		g_Config.memStickDirectory = Path(myDocsPath);
	} else if (state->installed) {
		File::Delete(PPSSPPpath / "installed.txt");
		state->installed = false;
		g_Config.memStickDirectory = PPSSPPpath / "memstick";
	} else {
		FILE *f = File::OpenCFile(PPSSPPpath / "installed.txt", "wb");
		if (f) {
			fclose(f);
		}

		const std::string myDocsPath = W32Util::UserDocumentsPath() + "/PPSSPP/";
		g_Config.memStickDirectory = Path(myDocsPath);
		state->installed = true;
	}
}

static void OnMemoryStickOther(SystemPageState *state) {
	const Path &PPSSPPpath = File::GetExeDirectory();
	if (state->otherinstalled) {
		auto di = GetI18NCategory(I18NCat::DIALOG);
		std::string initialPath = g_Config.memStickDirectory.ToCString();
		std::string folder = W32Util::BrowseForFolder2(MainWindow::GetHWND(), di->T("Choose PPSSPP save folder"), initialPath);
		if (folder.size()) {
			g_Config.memStickDirectory = Path(folder);
			FILE *f = File::OpenCFile(PPSSPPpath / "installed.txt", "wb");
			if (f) {
				std::string utfstring("\xEF\xBB\xBF");
				utfstring.append(folder);
				fwrite(utfstring.c_str(), 1, utfstring.length(), f);
				fclose(f);
			}
			state->installed = false;
		}
		else
			state->otherinstalled = false;
	}
	else {
		File::Delete(PPSSPPpath / "installed.txt");
		state->memstickMyDocEnabled = true;
		state->otherinstalled = false;
		state->installed = false;
		g_Config.memStickDirectory = PPSSPPpath / "memstick";
	}
}

#endif

static void OnJitAffectingSetting() {
	System_PostUIMessage(UIMessage::REQUEST_CLEAR_JIT);
}

// A firmware only has the files of the model it was installed for, and its XMB looks for the files of
// the model we report. So a change to a model the installed firmware doesn't fit gets a warning.
static void OnPSPModelChanged(SettingsPageHost *host, int previous) {
	if (g_Config.iPSPModel == previous) {
		return;
	}
	InstalledFirmwareInfo firmware;
	ReadInstalledFirmwareInfo(GetSysDirectory(DIRECTORY_NAND), &firmware, false);
	if (InstalledFirmwareFitsModel(firmware, g_Config.iPSPModel)) {
		return;
	}
	auto di = GetI18NCategory(I18NCat::DIALOG);
	auto sy = GetI18NCategory(I18NCat::SYSTEM);
	const std::string message = ApplySafeSubstitutions(
		sy->T("FirmwareOtherModel", "Firmware %1 was installed for a different PSP model than the selected one, so the XMB may not work until you install it again."),
		firmware.version);
	host->PageScreenManager()->push(new UI::MessagePopupScreen(sy->T("PSP Model"), message, di->T("OK"), di->T("Cancel"), [host, previous](bool yes) {
		if (!yes) {
			g_Config.iPSPModel = previous;
		}
		// Either way, so the next change compares against the model now set.
		host->RecreatePageViews();
	}));
}

// Using SYSTEM translations
// TODO: Does PSPModel really belong here?
// Save sync: what it's doing, and the sign-in code while signing in to Drive. Polls SaveSync.
class SaveSyncStatusView : public UI::InfoItem {
public:
	SaveSyncStatusView(std::string_view text) : UI::InfoItem(text, "") {
		lastPhase_ = SaveSync::GetStatus().phase;
		Refresh();
	}
	void Update() override {
		UI::InfoItem::Update();
		double now = time_now_d();
		if (now - lastRefresh_ >= 0.25) {
			lastRefresh_ = now;
			Refresh();
		}
	}

private:
	void Refresh() {
		auto sy = GetI18NCategory(I18NCat::SYSTEM);
		SaveSync::Status status = SaveSync::GetStatus();
		std::string text;
		switch (status.phase) {
		case SaveSync::Phase::Idle: text = sy->T("Not syncing"); break;
		case SaveSync::Phase::WaitingForPeer: text = sy->T("Waiting for the other device..."); break;
		case SaveSync::Phase::Connecting: text = sy->T("Connecting..."); break;
		case SaveSync::Phase::Comparing: text = sy->T("Comparing saves..."); break;
		case SaveSync::Phase::Transferring: text = StringFromFormat("%d / %d", status.sent + status.received, status.total); break;
		case SaveSync::Phase::Done: text = sy->T("Done"); break;
		case SaveSync::Phase::Failed: text = sy->T("Failed"); break;
		}
		if (g_Config.iSaveSyncMethod == (int)SaveSync::Method::GoogleDrive && SaveSync::GetDriveLogin() == SaveSync::DriveLogin::WaitingForUser) {
			std::string code = SaveSync::DriveUserCode();
			text = code.empty() ? std::string(sy->T("Connecting...")) : ApplySafeSubstitutions(sy->T("Code: %1"), code);
		}
		SetRightText(text);

		// Tell once, when it ends.
		if (status.phase != lastPhase_) {
			if (status.phase == SaveSync::Phase::Done) {
				g_OSD.Show(OSDType::MESSAGE_SUCCESS, sy->T(status.message), 4.0f, "savesync");
			} else if (status.phase == SaveSync::Phase::Failed && status.message != "Cancelled") {
				g_OSD.Show(OSDType::MESSAGE_ERROR, sy->T(status.message), 5.0f, "savesync");
			}
			lastPhase_ = status.phase;
		}
		std::string loginError = SaveSync::DriveLoginError();
		if (!loginError.empty() && loginError != lastLoginError_) {
			g_OSD.Show(OSDType::MESSAGE_ERROR, sy->T(loginError), 5.0f, "savesync-login");
		}
		lastLoginError_ = loginError;
	}

	double lastRefresh_ = 0.0;
	SaveSync::Phase lastPhase_;
	std::string lastLoginError_;
};

// Google Drive SAVEDATA sync: the connected account, or what the sync is doing. Polls the sync and
// sign-in state, and tells about failures once in an OSD message.
class GDriveStatusView : public UI::InfoItem {
public:
	GDriveStatusView(std::string_view text, bool account) : UI::InfoItem(text, ""), account_(account) {
		lastPhase_ = GoogleDriveSync::GetStatus().phase;
		lastError_ = GoogleDriveAuth::LastError();
		Refresh();
	}
	void Update() override {
		UI::InfoItem::Update();
		double now = time_now_d();
		if (now - lastRefresh_ >= 0.25) {
			lastRefresh_ = now;
			Refresh();
		}
	}

private:
	void Refresh() {
		auto sy = GetI18NCategory(I18NCat::SYSTEM);
		GoogleDriveAuth::State auth = GoogleDriveAuth::GetState();
		if (account_) {
			switch (auth) {
			case GoogleDriveAuth::State::NotConfigured: SetRightText(sy->T("Not set up in this build")); break;
			case GoogleDriveAuth::State::SignedOut: SetRightText(sy->T("Disconnected")); break;
			case GoogleDriveAuth::State::WaitingForBrowser: SetRightText(sy->T("Waiting for the browser...")); break;
			case GoogleDriveAuth::State::SignedIn: SetRightText(GoogleDriveAuth::AccountName()); break;
			}
			// The account row tells about sign-in errors, the status row about sync errors.
			std::string error = GoogleDriveAuth::LastError();
			if (!error.empty() && error != lastError_) {
				g_OSD.Show(OSDType::MESSAGE_ERROR, sy->T(error), 5.0f, "gdrive-login");
			} else if (auth == GoogleDriveAuth::State::SignedIn && lastAuth_ == GoogleDriveAuth::State::WaitingForBrowser) {
				g_OSD.Show(OSDType::MESSAGE_SUCCESS, ApplySafeSubstitutions(sy->T("Connected to Google Drive as %1"), GoogleDriveAuth::AccountName()), 4.0f, "gdrive-login");
			}
			lastError_ = error;
			lastAuth_ = auth;
			return;
		}

		GoogleDriveSync::Status status = GoogleDriveSync::GetStatus();
		std::string text;
		if (auth != GoogleDriveAuth::State::SignedIn) {
			text = sy->T("Disconnected");
		} else if (!g_Config.bEnableGDriveSync) {
			text = sy->T("Off");
		} else {
			switch (status.phase) {
			case GoogleDriveSync::Phase::Off:
			case GoogleDriveSync::Phase::Idle: text = sy->T("Not synced yet"); break;
			case GoogleDriveSync::Phase::Syncing: text = sy->T("Syncing SAVEDATA..."); break;
			case GoogleDriveSync::Phase::Done: {
				char clock[16] = "";
				time_t t = (time_t)status.finishedAt;
				struct tm *local = localtime(&t);
				if (local) {
					strftime(clock, sizeof(clock), "%H:%M", local);
				}
				text = ApplySafeSubstitutions(sy->T("Synced (%1)"), clock);
				break;
			}
			case GoogleDriveSync::Phase::Failed: text = sy->T(status.error); break;
			}
		}
		SetRightText(text);

		if (status.phase != lastPhase_) {
			if (status.phase == GoogleDriveSync::Phase::Failed && status.error != "Cancelled") {
				g_OSD.Show(OSDType::MESSAGE_ERROR, sy->T(status.error), 5.0f, "gdrive-sync");
			}
			lastPhase_ = status.phase;
		}
	}

	bool account_;
	double lastRefresh_ = 0.0;
	GoogleDriveSync::Phase lastPhase_;
	GoogleDriveAuth::State lastAuth_ = GoogleDriveAuth::State::SignedOut;
	std::string lastError_;
};

static void AddGoogleDriveSyncSettings(SettingsPage *page) {
	using namespace UI;

	page->Header("Google Drive SAVEDATA sync");
	if (!GoogleDriveConfig::IsConfigured()) {
		page->Custom("Fill in Core/Net/GoogleDriveConfig.h to use Google Drive sync", [](UI::ViewGroup *parent) -> UI::View * {
			NoticeView *notice = parent->Add(new NoticeView(NoticeLevel::WARN, T(I18NCat::SYSTEM, "Fill in Core/Net/GoogleDriveConfig.h to use Google Drive sync"), ""));
			notice->SetWrapText(true);
			return notice;
		});
		return;
	}

	page->Setting(&g_Config.bEnableGDriveSync).OnChange([](UI::EventParams &e) {
		if (g_Config.bEnableGDriveSync) {
			GoogleDriveSync::SyncAllNow();
		}
	}).Hint({ I18NCat::SYSTEM, "GDriveSyncHint", "Keeps PSP/SAVEDATA in a PPSSPP_Saves folder on your Google Drive: when a game starts, when it saves, and when it closes. The newer copy wins, and a save that gets replaced is kept in PSP/SAVEDATA_BACKUP first. PPSSPP can only see the files it puts on your Drive." });

	page->Custom("Google account", [](UI::ViewGroup *parent) -> UI::View * {
		return parent->Add(new GDriveStatusView(T(I18NCat::SYSTEM, "Google account"), true));
	});
	page->Custom("Sync status", [](UI::ViewGroup *parent) -> UI::View * {
		return parent->Add(new GDriveStatusView(T(I18NCat::SYSTEM, "Sync status"), false));
	});

	page->Choice("Connect Google account", ImageID("I_LINK_OUT")).EnabledFunc([] {
		return GoogleDriveAuth::GetState() == GoogleDriveAuth::State::SignedOut;
	}).OnClick([](UI::EventParams &e) {
		GoogleDriveAuth::StartSignIn();
	}).Hint({ I18NCat::SYSTEM, "GDriveConnectHint", "Opens Google's sign-in page in your browser. Pick your account and allow access, then come back to PPSSPP." });
	page->Choice("Disconnect Google account").EnabledFunc([] {
		GoogleDriveAuth::State state = GoogleDriveAuth::GetState();
		return !GoogleDriveSync::IsBusy() && (state == GoogleDriveAuth::State::SignedIn || state == GoogleDriveAuth::State::WaitingForBrowser);
	}).OnClick([](UI::EventParams &e) {
		if (GoogleDriveAuth::GetState() == GoogleDriveAuth::State::WaitingForBrowser) {
			GoogleDriveAuth::CancelSignIn();
		} else {
			GoogleDriveAuth::SignOut();
		}
	});
	page->Choice("Sync saves now").EnabledFunc([] {
		return g_Config.bEnableGDriveSync && !GoogleDriveSync::IsBusy() && GoogleDriveAuth::GetState() == GoogleDriveAuth::State::SignedIn;
	}).OnClick([](UI::EventParams &e) {
		GoogleDriveSync::SyncAllNow();
	});
}

static void BuildSaveSyncPage(SettingsPage *page) {
	using namespace UI;
	SettingsPageHost *host = page->Host();
	const bool drive = g_Config.iSaveSyncMethod == (int)SaveSync::Method::GoogleDrive;

	page->Header("Save sync");
	page->Setting(&g_Config.iSaveSyncMethod).EnabledFunc([] {
		return !SaveSync::IsBusy();
	}).OnChange([host](UI::EventParams &e) {
		host->RecreatePageViews();
	}).Hint({ I18NCat::SYSTEM, "SaveSyncMethodHint", "P2P sends the saves straight to the other device over the P2P tunnel, with both devices on. Google Drive keeps them in a hidden folder on your Drive, so the other device can pick them up later. Either way, the newer copy of each save wins, and the one it replaces is kept in PSP/SYSTEM/SAVESYNC_BACKUP." });
	page->Setting(&g_Config.bSaveSyncStates).EnabledFunc([] {
		return !SaveSync::IsBusy();
	}).Hint({ I18NCat::SYSTEM, "SaveSyncStatesHint", "Save states are much bigger than game saves. Over P2P, they're only synced if both devices have this on." });

	page->Custom("Sync status", [](UI::ViewGroup *parent) -> UI::View * {
		return parent->Add(new SaveSyncStatusView(T(I18NCat::SYSTEM, "Sync status")));
	});

	if (!drive) {
		// The host waits and the client starts, like the tunnel itself.
		const bool isHost = g_Config.iP2PRole == (int)P2PTunnel::Role::Host;
		page->Choice(isHost ? "Wait for sync" : "Sync now").EnabledFunc([] {
			return !SaveSync::IsBusy() && !PSP_IsInited();
		}).OnClick([isHost](UI::EventParams &e) {
			if (isHost) {
				SaveSync::StartP2PHost();
			} else {
				SaveSync::StartP2PClient();
			}
		}).Hint({ I18NCat::SYSTEM, "SaveSyncP2PHint", "First connect the two devices with the P2P tunnel (Networking settings). Then the host taps \"Wait for sync\", and the client \"Sync now\"." });
	} else {
		SaveSync::DriveLogin login = SaveSync::GetDriveLogin();
		if (login == SaveSync::DriveLogin::NotConfigured) {
			page->Custom("Google Drive isn't set up in this build", [](UI::ViewGroup *parent) -> UI::View * {
				NoticeView *notice = parent->Add(new NoticeView(NoticeLevel::WARN, T(I18NCat::SYSTEM, "Google Drive isn't set up in this build"), ""));
				notice->SetWrapText(true);
				return notice;
			});
		} else {
			page->Choice("Sync now").EnabledFunc([] {
				return !SaveSync::IsBusy() && !PSP_IsInited() && SaveSync::GetDriveLogin() == SaveSync::DriveLogin::SignedIn;
			}).OnClick([](UI::EventParams &e) {
				SaveSync::StartDrive();
			});
			page->Choice("Sign in to Google Drive").EnabledFunc([] {
				return SaveSync::GetDriveLogin() == SaveSync::DriveLogin::SignedOut;
			}).OnClick([](UI::EventParams &e) {
				SaveSync::StartDriveLogin();
			}).Hint({ I18NCat::SYSTEM, "DriveSignInHint", "A code appears under Sync status. Open google.com/device on any phone or computer, enter the code, and allow access. PPSSPP can only see its own hidden folder on your Drive." });
			page->Choice("Open google.com/device", ImageID("I_LINK_OUT")).EnabledFunc([] {
				return SaveSync::GetDriveLogin() == SaveSync::DriveLogin::WaitingForUser;
			}).OnClick([](UI::EventParams &e) {
				std::string url = SaveSync::DriveVerificationUrl();
				System_LaunchUrl(LaunchUrlType::BROWSER_URL, url.empty() ? "https://www.google.com/device" : url);
			});
			page->Choice("Sign out of Google Drive").EnabledFunc([] {
				return !SaveSync::IsBusy() && SaveSync::GetDriveLogin() != SaveSync::DriveLogin::SignedOut;
			}).OnClick([](UI::EventParams &e) {
				SaveSync::DriveSignOut();
			});
		}
	}

	page->Choice({ I18NCat::DIALOG, "Cancel" }).EnabledFunc([] {
		return SaveSync::IsBusy();
	}).OnClick([](UI::EventParams &e) {
		SaveSync::Cancel();
	});
}

static void BuildPSPSettingsPage(SettingsPage *page) {
	SettingsPageHost *host = page->Host();

	page->Header("PSP system settings");

	// The ordering here is simply mapping directly to PSP_SYSTEMPARAM_LANGUAGE_*.
	page->Setting(&g_Config.iLanguage);
	const int modelShown = g_Config.iPSPModel;
	page->Setting(&g_Config.iPSPModel).EnabledFunc([] {
		return !PSP_IsInited();
	}).OnChange([host, modelShown](UI::EventParams &) {
		OnPSPModelChanged(host, modelShown);
	});
	page->Custom("Nickname", [host](UI::ViewGroup *parent) {
		return AddNicknameChoice(host, parent);
	});
	page->Setting(&g_Config.iDateFormat);
	page->Setting(&g_Config.iTimeFormat);
	page->Setting(&g_Config.bDayLightSavings);
	page->Setting(&g_Config.iButtonPreference);

	// How much of PPSSPP looks like the PSP's own system software. The firmware styles take the art
	// from an installed firmware dump, so they're greyed out without one. (The UI sound theme is on
	// the audio page.)
	// Checked here and not in EnabledFunc, which runs every frame: these look for files, which is slow
	// on Android when the memstick is a content URI.
	const bool firmwareArtAvailable = ImposeHomeScreen::FirmwareArtAvailable();
	const bool gameBootAvailable = GameBootAnimation::Available();
	page->Setting(&g_Config.iHomeScreenStyle).EnabledFunc([firmwareArtAvailable] {
		return firmwareArtAvailable;
	});
	page->Setting(&g_Config.bGameBootAnimation).EnabledFunc([gameBootAvailable] {
		return gameBootAvailable;
	});
}

void BuildSystemSettings(SettingsPage *page, SystemPageState *state) {
	using namespace UI;

	SettingsPageHost *host = page->Host();

	page->Header();
	page->Link({I18NCat::SYSTEM, "PSP system settings"}, I18NCat::SYSTEM, &BuildPSPSettingsPage).Image(ImageID("I_PSP"));

	page->Choice({I18NCat::SYSTEM, "PSP firmware (XMB)"}).OpensScreen().OnClick([host](UI::EventParams &) {
		host->PageScreenManager()->push(new FirmwareScreen(host->PageGamePath()));
	}).Image(ImageID("I_XMB"));

	page->Header("Emulation");

	page->Setting(&g_Config.bForceLagSync).Disabled(&g_Config.bAutoFrameSkip).Hint({I18NCat::SYSTEM, "LowLatencyCPUTiming Tip", "Runs emulation in step with real time instead of a frame at a time, for less audio, input and network delay. Uses a little more CPU, and goes back to normal timing when the device is too busy. Previously called \"Force real clock sync\"."});
	page->Setting(&g_Config.iLockedCPUSpeed).Hint({I18NCat::SYSTEM, "SystemClockSpeed Tip", "Changing the clock speed can affect performance and stability"});
	page->Setting(&g_Config.bFastMemory).OnChange([](UI::EventParams &e) {
		OnJitAffectingSetting();
	});
	page->Setting(&g_Config.bIgnoreBadMemAccess);
	if (System_GetPropertyBool(SYSPROP_ENOUGH_RAM_FOR_FULL_ISO)) {
		page->Setting(&g_Config.bCacheFullIsoInRam).EnabledFunc([] {
			return !PSP_IsInited();
		});
	}
	page->Setting(&g_Config.iIOTimingMethod);

	page->Header("Cheats");
	page->Setting(&g_Config.bEnableCheats);
	page->Setting(&g_Config.bEnablePlugins);

	page->Header({I18NCat::SAVEDATA, "Save states"});  // Borrow this string from the savedata manager

	page->Setting(&g_Config.bEnableStateUndo);
	page->Setting(&g_Config.bConfirmLoadState);

	page->Setting(&g_Config.iSaveStateSlotCount);

	// NOTE: We will soon support more states, but we'll keep this niche feature limited to the first five.
	page->Setting(&g_Config.iAutoLoadSaveState).Setup([](View *view) {
		if (g_Config.iAutoLoadSaveState != 1) {
			static_cast<PopupMultiChoice *>(view)->HideChoice(1);  // Hide "Oldest Save" if not using that mode. It doesn't make sense.
		}
	});
	page->Setting(&g_Config.bAutoSaveStateOnExit);
	page->Link("Save sync", I18NCat::SYSTEM, &BuildSaveSyncPage);

	AddGoogleDriveSyncSettings(page);

	page->Header("PSP storage settings");

	if (System_GetPropertyBool(SYSPROP_HAS_OPEN_DIRECTORY)) {
		page->Choice("Show Memory Stick folder").OnClick([](UI::EventParams &p) {
			System_LaunchUrl(LaunchUrlType::LOCAL_FOLDER, g_Config.memStickDirectory.ToString());
		});
	}

#if PPSSPP_PLATFORM(MAC) || PPSSPP_PLATFORM(IOS)
	bool showItHere = true;
#if PPSSPP_PLATFORM(IOS_APP_STORE)
	if (g_Config.memStickDirectory == DarwinFileSystemServices::defaultMemoryStickPath()) {
		// We still keep a way to access it on the developer tools screen.
		showItHere = false;
	}
#endif
	if (showItHere) {
		page->Choice("Set Memory Stick folder").OnClick([host](UI::EventParams &) {
			SetMemStickDirDarwin(host->PageRequesterToken());
		});
	}
#endif

	auto addMemstickPath = [host, &page]() {
		page->Custom("Memory Stick folder", [host](UI::ViewGroup *parent) -> UI::View * {
			Choice *memstickPath = parent->Add(new ChoiceWithCallbackValueDisplay(T(I18NCat::SYSTEM, "Memory Stick folder"), []() {
				return GetMemstickFolderDisplayName(g_Config.memStickDirectory);
			}));
			memstickPath->OnClick.Add([host](UI::EventParams &e) {
				host->PageScreenManager()->push(new MemStickScreen(false));
			});
			return memstickPath;
		}).OpensScreen().EnabledFunc([] {
			return !PSP_IsInited();
		});
	};

#if PPSSPP_PLATFORM(ANDROID)
	if (System_GetPropertyInt(SYSPROP_DEVICE_TYPE) != DEVICE_TYPE_VR) {
		addMemstickPath();
	}
#elif defined(_WIN32)
#if PPSSPP_PLATFORM(UWP)
	addMemstickPath();
#else
	page->Bool(&state->installed, "Memory Stick in My Documents").Enabled(&state->memstickMyDocEnabled).OnChange([state](UI::EventParams &e) {
		OnMemoryStickMyDoc(state);
	});
	page->Bool(&state->otherinstalled, "Memory Stick in installed.txt").Enabled(&state->memstickOtherEnabled).OnChange([state](UI::EventParams &e) {
		OnMemoryStickOther(state);
	});

	if (!System_GetPropertyBool(SYSPROP_CAN_GET_FREE_SPACE_FAST)) {
		// It might be slow, so use an option.
		page->Setting(&g_Config.bReportAccurateFreeStorageSpace);
	}
#endif
#endif
	page->Setting(&g_Config.bMemStickInserted);
	page->Setting(&g_Config.iMemStickSizeGB);


#if PPSSPP_PLATFORM(WINDOWS) && !PPSSPP_PLATFORM(UWP)
	page->Header("Recording");
	page->Setting(&g_Config.bDumpFrames);
	page->Setting(&g_Config.bDumpVideoOutput);
	page->Setting(&g_Config.bDumpAudio);
	page->Setting(&g_Config.bSaveLoadResetsAVdumping);
#endif
}
