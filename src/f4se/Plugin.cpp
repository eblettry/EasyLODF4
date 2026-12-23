// EasyLODF4's F4SE plugin: keeps the installed EasyLODF4 mod up to date while you play. When the
// game starts (load order changes) and after each save (settlement building, scrapping, quest
// progress) it starts "EasyLODF4.exe --update" in the background, at low CPU and disk priority,
// at most once every few minutes. The program rebuilds only what changed, with the settings of its
// window, into a holding folder; the plugin copies that into the mod when the game cannot be reading
// LOD (it starts, or a save is about to load), so the game never loads a file being rewritten.
//
// It uses F4SE's messaging only: no game code, addresses or structures. So the same DLL loads on
// the original game (F4SE 0.6, which calls F4SEPlugin_Query) and on the next-gen and Anniversary
// updates (F4SE 0.7, which reads F4SEPlugin_Version), declaring itself address- and
// structure-independent.
//
// Settings: EasyLODF4.ini next to the DLL (written by EasyLODF4.exe): Exe=, UpdateOnStart=,
// UpdateOnSave=, MinutesBetweenUpdates=. Log: Documents\My Games\Fallout4\F4SE\EasyLODF4.log.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shlobj.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>

#include "../fo4/Pending.h"

namespace {

// ---- the F4SE plugin interface (PluginAPI.h): plain C structures, the same in 0.6 and 0.7 ----

using PluginHandle = std::uint32_t;

struct F4SEInterface {
	std::uint32_t f4seVersion;
	std::uint32_t runtimeVersion;
	std::uint32_t editorVersion;
	std::uint32_t isEditor;
	void* (*QueryInterface)(std::uint32_t id);
	PluginHandle (*GetPluginHandle)();
	std::uint32_t (*GetReleaseIndex)();
};

struct PluginInfo {
	std::uint32_t infoVersion;
	const char* name;
	std::uint32_t version;
};

struct F4SEMessagingInterface {
	struct Message {
		const char* sender;
		std::uint32_t type;
		std::uint32_t dataLen;
		void* data;
	};
	using EventCallback = void (*)(Message* msg);
	std::uint32_t interfaceVersion;
	bool (*RegisterListener)(PluginHandle listener, const char* sender, EventCallback handler);
	bool (*Dispatch)(PluginHandle sender, std::uint32_t messageType, void* data, std::uint32_t dataLen, const char* receiver);
	void* (*GetEventDispatcher)(std::uint32_t dispatcherId);
};

constexpr std::uint32_t kInterfaceMessaging = 1;
enum : std::uint32_t {
	kMessagePostLoad = 0,
	kMessagePostPostLoad,
	kMessagePreLoadGame,
	kMessagePostLoadGame,
	kMessagePreSaveGame,
	kMessagePostSaveGame,
	kMessageDeleteGame,
	kMessageInputLoaded,
	kMessageNewGame,
	kMessageGameLoaded,
	kMessageGameDataReady,
};

constexpr std::uint32_t kPluginVersion = 0x01020100;  // 1.2.1

// ---- settings and log ----

std::filesystem::path gDir;  // the DLL's folder (Data\F4SE\Plugins)
std::filesystem::path gExe, gModFolder;
bool gOnStart = true, gOnSave = true;
std::chrono::minutes gGap{3};
std::mutex gLogMutex;
std::filesystem::path gLogPath;

void log(const std::string& s)
{
	std::lock_guard lock(gLogMutex);
	if (gLogPath.empty())
		return;
	std::ofstream f(gLogPath, std::ios::app);
	const std::time_t t = std::time(nullptr);
	char stamp[32] = {};
	std::tm tm{};
	localtime_s(&tm, &t);
	std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm);
	f << stamp << "  " << s << "\n";
}

std::wstring widen(const std::string& s)
{
	if (s.empty())
		return {};
	std::wstring w(static_cast<size_t>(MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0)), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), static_cast<int>(w.size()));
	return w;
}

std::string narrow(const std::wstring& w)
{
	if (w.empty())
		return {};
	std::string s(static_cast<size_t>(WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr)), '\0');
	WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), static_cast<int>(s.size()), nullptr, nullptr);
	return s;
}

void readSettings()
{
	wchar_t self[MAX_PATH * 4] = {};
	HMODULE module = nullptr;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&readSettings), &module);
	GetModuleFileNameW(module, self, static_cast<DWORD>(std::size(self)));
	gDir = std::filesystem::path(self).parent_path();

	PWSTR docs = nullptr;
	if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) {
		gLogPath = std::filesystem::path(docs) / L"My Games" / L"Fallout4" / L"F4SE";
		std::error_code ec;
		std::filesystem::create_directories(gLogPath, ec);
		gLogPath /= L"EasyLODF4.log";
		std::ofstream(gLogPath, std::ios::trunc);  // a new log each game session
		CoTaskMemFree(docs);
	}

	std::ifstream f(gDir / L"EasyLODF4.ini");
	std::string line;
	while (std::getline(f, line)) {
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		const auto eq = line.find('=');
		if (line.empty() || line[0] == ';' || eq == std::string::npos)
			continue;
		const std::string key = line.substr(0, eq), value = line.substr(eq + 1);
		try {
			if (key == "Exe")
				gExe = std::filesystem::path(widen(value));
			else if (key == "ModFolder")
				gModFolder = std::filesystem::path(widen(value));
			else if (key == "UpdateOnStart")
				gOnStart = std::stoi(value) != 0;
			else if (key == "UpdateOnSave")
				gOnSave = std::stoi(value) != 0;
			else if (key == "MinutesBetweenUpdates")
				gGap = std::chrono::minutes(std::max(0, std::stoi(value)));
		} catch (...) {
		}
	}
}

// ---- the updates: one at a time, on a thread of their own ----

std::mutex gMutex;
std::condition_variable gWake;
bool gWanted = false;
std::string gReason;

void request(const std::string& reason)
{
	{
		std::lock_guard lock(gMutex);
		gWanted = true;
		gReason = reason;
	}
	gWake.notify_one();
}

// Runs one update and waits for it; its exit code (3: another build was running).
DWORD runUpdate()
{
	std::wstring cmd = L"\"" + gExe.wstring() + L"\" --update";
	STARTUPINFOW si{};
	si.cb = sizeof(si);
	PROCESS_INFORMATION pi{};
	// not tied to the game: if you quit while it runs, it finishes on its own
	if (!CreateProcessW(gExe.c_str(), cmd.data(), nullptr, nullptr, FALSE, BELOW_NORMAL_PRIORITY_CLASS | DETACHED_PROCESS,
			nullptr, gExe.parent_path().c_str(), &si, &pi)) {
		log("cannot start " + narrow(gExe.wstring()) + " (error " + std::to_string(GetLastError()) + ")");
		return 1;
	}
	CloseHandle(pi.hThread);
	WaitForSingleObject(pi.hProcess, INFINITE);
	DWORD code = 1;
	GetExitCodeProcess(pi.hProcess, &code);
	CloseHandle(pi.hProcess);
	return code;
}

void worker()
{
	auto last = std::chrono::steady_clock::now() - gGap;
	for (;;) {
		std::string reason;
		{
			std::unique_lock lock(gMutex);
			gWake.wait(lock, [] { return gWanted; });
			// not more often than every few minutes (autosaves come often); later saves join in
			while (std::chrono::steady_clock::now() - last < gGap)
				gWake.wait_until(lock, last + gGap);
			gWanted = false;
			reason = gReason;
		}
		last = std::chrono::steady_clock::now();
		log("updating LOD (" + reason + ")...");
		const auto t0 = std::chrono::steady_clock::now();
		const DWORD code = runUpdate();
		const auto secs = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - t0).count();
		if (code == 0)
			log("LOD updated in " + std::to_string(secs) + " s: it goes into the game the next time you load a save or start the game");
		else if (code == 75) {
			log("another EasyLODF4 build is running: trying again later");
			request(reason);
		} else
			log("the update failed (exit code " + std::to_string(code) + "): see EasyLODF4 Output.log next to EasyLODF4.exe");
	}
}

// Copies a finished background update into the mod, at a moment the game is not reading LOD (it
// starts, or a save is about to load). Never while a build runs: it holds the builds' lock.
void applyHeld(const char* when)
{
	if (gModFolder.empty())
		return;
	HANDLE lock = CreateMutexW(nullptr, FALSE, L"Local\\EasyLODF4.Build");
	if (!lock)
		return;
	const DWORD w = WaitForSingleObject(lock, 0);
	if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) {
		CloseHandle(lock);
		log(std::string("an update is still running: its LOD goes in next time (") + when + ")");
		return;
	}
	const auto r = easylodf4::pending::apply(gModFolder);
	ReleaseMutex(lock);
	CloseHandle(lock);
	if (r.any())
		log(std::string("LOD update applied (") + when + "): " + std::to_string(r.copied) + " files copied in, " + std::to_string(r.removed) + " removed" +
			(r.failed ? ", " + std::to_string(r.failed) + " in use (next time)" : "") +
			(r.added || r.removed ? "; " + std::to_string(r.added) + " new and " + std::to_string(r.removed) +
					" removed files reach the game after you deploy mods in your mod manager (changed ones already have)"
								  : ""));
}

PluginHandle gHandle = 0;
F4SEMessagingInterface* gMessaging = nullptr;

void onMessage(F4SEMessagingInterface::Message* msg)
{
	if (!msg)
		return;
	switch (msg->type) {
	case kMessagePostPostLoad:
		applyHeld("game started");
		if (gOnStart)
			request("game started: load order changes");
		break;
	case kMessagePreLoadGame:
		applyHeld("loading a save");
		break;
	case kMessageNewGame:
		applyHeld("new game");
		break;
	case kMessagePostSaveGame:
		if (gOnSave)
			request(std::string("saved") + (msg->data && msg->dataLen ? std::string(": ") + static_cast<const char*>(msg->data) : std::string()));
		break;
	default:
		break;
	}
}

bool load(const F4SEInterface* f4se)
{
	readSettings();
	log("EasyLODF4 plugin 1.2.1 (F4SE " + std::to_string(f4se->f4seVersion >> 24) + "." + std::to_string((f4se->f4seVersion >> 16) & 0xFF) + "." +
		std::to_string((f4se->f4seVersion >> 4) & 0xFFF) + ", game " + std::to_string(f4se->runtimeVersion >> 24) + "." +
		std::to_string((f4se->runtimeVersion >> 16) & 0xFF) + "." + std::to_string((f4se->runtimeVersion >> 4) & 0xFFF) + ")");
	if (f4se->isEditor)
		return false;
	std::error_code ec;
	if (gExe.empty() || !std::filesystem::exists(gExe, ec)) {
		log("EasyLODF4.exe not found (" + narrow(gExe.wstring()) + "): build once from EasyLODF4's window with the plugin option on");
		return true;  // loaded, idle
	}
	gHandle = f4se->GetPluginHandle();
	gMessaging = static_cast<F4SEMessagingInterface*>(f4se->QueryInterface(kInterfaceMessaging));
	if (!gMessaging || !gMessaging->RegisterListener(gHandle, "F4SE", onMessage)) {
		log("F4SE messaging is not available: no background updates");
		return true;
	}
	log("updates with " + narrow(gExe.wstring()) + std::string(gOnStart ? ", when the game starts" : "") + (gOnSave ? ", after saving" : "") + ", at most every " +
		std::to_string(gGap.count()) + " minutes");
	std::thread(worker).detach();
	return true;
}

}  // namespace

extern "C" {

// F4SE 0.7 (next-gen, Anniversary): what the plugin is and that it depends on no game version.
struct F4SEPluginVersionData {
	std::uint32_t dataVersion;
	std::uint32_t pluginVersion;
	char name[256];
	char author[256];
	std::uint32_t addressIndependence;
	std::uint32_t structureIndependence;
	std::uint32_t compatibleVersions[16];
	std::uint32_t seVersionRequired;
	std::uint32_t reservedNonBreaking;
	std::uint32_t reservedBreaking;
};

__declspec(dllexport) F4SEPluginVersionData F4SEPlugin_Version = {
	1,               // dataVersion
	kPluginVersion,  // pluginVersion
	"EasyLODF4",
	"EasyLODF4",
	1,  // addressIndependence: kAddressIndependence_Signatures (it uses no game addresses at all)
	1,  // structureIndependence: kStructureIndependence_NoStructs (it uses no game structures)
	{0},
	0,
	0,
	0,
};

// F4SE 0.6 (the original game).
__declspec(dllexport) bool F4SEPlugin_Query(const F4SEInterface* f4se, PluginInfo* info)
{
	info->infoVersion = 1;
	info->name = "EasyLODF4";
	info->version = kPluginVersion;
	return f4se && !f4se->isEditor;
}

__declspec(dllexport) bool F4SEPlugin_Load(const F4SEInterface* f4se) { return f4se && load(f4se); }

}
