#pragma once

// Interface between the shared ImGui frontend ("host", replaces wxWidgets) and the platform shell that owns the window:
//   - win32/HostMainWin32.cpp: plain Win32 window, used to test the frontend on a PC
//   - uwp/HostMainUWP.cpp: UWP CoreApplication, used on Xbox (Dev Mode) and as a Windows UWP app
//
// The shell implements WindowSystem::Create() (called from main.cpp), creates the window, calls HostApp::Initialize()
// and then HostApp::RunFrame() in its event loop.

#include "interface/WindowSystem.h"

#include <functional>

namespace HostPlatform
{
	// window the launcher and the emulator render into
	WindowSystem::WindowHandleInfo GetRenderTarget();

	// asynchronously asks the user for a folder (game folder) or file (game file). The callback runs on the UI thread,
	// with an empty path if the user cancelled. Platforms without pickers call it with an empty path
	void PickFolder(std::function<void(const fs::path&)> onPicked);
	void PickFile(std::function<void(const fs::path&)> onPicked);

	// shows the platform's on-screen keyboard if it has one (Xbox) for the focused ImGui text field
	void ShowTextInput(bool show);

	// true when running on an Xbox console
	bool IsXbox();

	// ask the shell to close the app at the next opportunity
	void RequestQuit();

	// short name for the UI ("Win32", "UWP", "Xbox")
	const char* GetName();

	// downloads a URL (https, follows redirects) into memory. Blocks, call it from a worker thread. progress gets the
	// received and total byte count (total is 0 if unknown). On failure returns false and describes the problem in error
	bool HttpGet(const std::string& url, std::vector<uint8>& out, std::string& error, const std::function<void(uint64 received, uint64 total)>& progress = {});
	// #958: POST a small JSON body, gives up after timeoutMs. True on a 2xx answer
	bool HttpPostJson(const std::string& url, const std::string& body, std::string& error, uint32 timeoutMs = 5000);

	// #947: installs an msix as an update of the running package (dependencies: framework packages like VCLibs).
	// Blocks, call it from a worker thread. On success the installer usually closes the app before this returns.
	// False with the reason (and HRESULT) in error if the platform can't or refused
	bool InstallPackageUpdate(const fs::path& package, const std::vector<fs::path>& dependencies, std::string& error);
	// #966 build number N of the installed package version 0.1.N.0, 0 if unknown (desktop host: CEMU_HOST_TEST_PACKAGE_BUILD)
	uint32 GetPackageBuild();

	// memory the app uses and the most it may use (UWP/Xbox: the app's memory budget, 0 if there is no fixed limit)
	void GetMemoryUsage(uint64& usage, uint64& limit);
}
