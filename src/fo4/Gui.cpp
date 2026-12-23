#include "Gui.h"

#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <thread>

namespace lodlite::fo4 {

namespace {

enum : int {
	IdTerrain = 100,
	IdObjects,
	IdGenerated,
	IdSave,
	IdSettlements,
	IdGrass,
	IdDebris,
	IdCarpet,
	IdDensity,
	IdThickness,
	IdHeight,
	IdDensityText,
	IdThicknessText,
	IdHeightText,
	IdTest,
	IdAtlas,
	IdDetail,
	IdBuild,
	IdOpen,
	IdLog,
	IdModFolder,
	IdBrowse,
	IdFull,
};
constexpr UINT WmLog = WM_APP + 1, WmDone = WM_APP + 2;

// Slider stops: grass card spacing (density), patch fullness (thickness), height.
constexpr std::array<float, 5> kSpacing = {512, 384, 256, 192, 128};
constexpr std::array<const wchar_t*, 5> kSpacingName = {L"Sparse", L"Light", L"Normal", L"Dense", L"Very dense"};
constexpr std::array<float, 6> kFullness = {0.5f, 1, 1.5f, 2, 3, 4};
constexpr std::array<float, 7> kHeight = {0.75f, 1, 1.25f, 1.5f, 1.75f, 2, 2.5f};
constexpr std::array<const wchar_t*, 4> kDetailName = {L"Normal", L"High", L"Ultra (also rebuilds the game's own LOD of big objects nearby)",
	L"Maximum (heaviest)"};
constexpr std::array<uint32_t, 4> kAtlasTile = {0, 256, 512, 1024};
constexpr std::array<const wchar_t*, 4> kAtlasName = {L"Off: each object its own full textures", L"256 pixels a texture (as the game's own LOD)",
	L"512 pixels a texture (sharper)", L"1024 pixels a texture (sharpest, biggest files)"};
constexpr std::array<const wchar_t*, 5> kTests = {L"Normal build", L"Test: everything distant drawn pink", L"Test: generated LOD drawn pink",
	L"Test: settlement builds drawn pink", L"Test: grass drawn pink"};

std::wstring widen(const std::string& s)
{
	if (s.empty())
		return {};
	std::wstring w(static_cast<size_t>(MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0)), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), static_cast<int>(w.size()));
	return w;
}

struct State {
	ToolOptions defaults;
	std::filesystem::path exeDir;
	std::function<int(const ToolOptions&, const std::function<void(const std::string&)>&)> build;
	HWND wnd = nullptr;
	HFONT font = nullptr;
	std::map<int, HWND> c;
	std::thread worker;
	std::atomic<bool> running{false};
	std::filesystem::path lastZip, lastOut;
	std::wstring modFolder;  // an installed mod's folder to update in place (empty: output folder + zip)
	int dpi = 96;
	int px(int v) const { return MulDiv(v, dpi, 96); }
};
State* g = nullptr;

std::filesystem::path iniPath() { return g->exeDir / "EasyLODF4.ini"; }

std::map<std::string, int> loadSettings()
{
	std::map<std::string, int> s = {{"terrain", 1}, {"objects", 1}, {"generated", 1}, {"save", 1}, {"settlements", 1}, {"grass", 1}, {"debris", 0}, {"carpet", 1}, {"atlas", 2}, {"detail", 1},
		{"density", 2}, {"thickness", 1}, {"height", 1}, {"test", 0}};
	std::ifstream f(iniPath());
	std::string line;
	while (std::getline(f, line)) {
		const auto eq = line.find('=');
		if (eq == std::string::npos)
			continue;
		if (line.substr(0, eq) == "modfolder") {
			g->modFolder = widen(line.substr(eq + 1));
			continue;
		}
		try {
			s[line.substr(0, eq)] = std::stoi(line.substr(eq + 1));
		} catch (...) {
		}
	}
	return s;
}

std::string narrow(const std::wstring& w)
{
	if (w.empty())
		return {};
	std::string s(static_cast<size_t>(WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr)), '\0');
	WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), static_cast<int>(s.size()), nullptr, nullptr);
	return s;
}

std::wstring modFolderText()
{
	std::wstring w(static_cast<size_t>(GetWindowTextLengthW(g->c[IdModFolder])) + 1, L'\0');
	w.resize(static_cast<size_t>(GetWindowTextW(g->c[IdModFolder], w.data(), static_cast<int>(w.size()))));
	while (!w.empty() && (w.back() == L' ' || w.back() == L'"'))
		w.pop_back();
	while (!w.empty() && (w.front() == L' ' || w.front() == L'"'))
		w.erase(0, 1);
	return w;
}

// A folder picker (the system's own dialog).
std::wstring pickFolder(HWND owner)
{
	std::wstring result;
	const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
	IFileOpenDialog* dlg = nullptr;
	if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) {
		DWORD opts = 0;
		dlg->GetOptions(&opts);
		dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
		dlg->SetTitle(L"The folder of the installed EasyLODF4 mod (in Vortex: the mod's staging folder)");
		IShellItem* item = nullptr;
		if (SUCCEEDED(dlg->Show(owner)) && SUCCEEDED(dlg->GetResult(&item))) {
			PWSTR path = nullptr;
			if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
				result = path;
				CoTaskMemFree(path);
			}
			item->Release();
		}
		dlg->Release();
	}
	if (SUCCEEDED(init))
		CoUninitialize();
	return result;
}

bool checked(int id) { return SendMessageW(g->c[id], BM_GETCHECK, 0, 0) == BST_CHECKED; }
int slider(int id) { return static_cast<int>(SendMessageW(g->c[id], TBM_GETPOS, 0, 0)); }
int testChoice() { return std::max(0, static_cast<int>(SendMessageW(g->c[IdTest], CB_GETCURSEL, 0, 0))); }

void saveSettings()
{
	std::ofstream f(iniPath());
	f << "terrain=" << checked(IdTerrain) << "\nobjects=" << checked(IdObjects) << "\ngenerated=" << checked(IdGenerated) << "\nsave=" << checked(IdSave)
	  << "\nsettlements=" << checked(IdSettlements) << "\ngrass=" << checked(IdGrass) << "\ndebris=" << checked(IdDebris) << "\ncarpet=" << checked(IdCarpet) << "\ndensity=" << slider(IdDensity)
	  << "\nthickness=" << slider(IdThickness) << "\nheight=" << slider(IdHeight) << "\ntest=" << testChoice() << "\natlas=" << static_cast<int>(SendMessageW(g->c[IdAtlas], CB_GETCURSEL, 0, 0))
	  << "\ndetail=" << static_cast<int>(SendMessageW(g->c[IdDetail], CB_GETCURSEL, 0, 0)) << "\nmodfolder=" << narrow(modFolderText()) << "\n";
}

void updateLabels()
{
	wchar_t buf[96];
	const int d = std::clamp(slider(IdDensity), 0, 4), t = std::clamp(slider(IdThickness), 0, 5), h = std::clamp(slider(IdHeight), 0, 6);
	swprintf(buf, 96, L"%ls (a card every %.0f units)", kSpacingName[d], kSpacing[d]);
	SetWindowTextW(g->c[IdDensityText], buf);
	swprintf(buf, 96, L"x%.1f", kFullness[t]);
	SetWindowTextW(g->c[IdThicknessText], buf);
	swprintf(buf, 96, L"%.0f %%", kHeight[h] * 100);
	SetWindowTextW(g->c[IdHeightText], buf);
	const bool objects = checked(IdObjects), grass = objects && checked(IdGrass), save = checked(IdSave);
	EnableWindow(g->c[IdGenerated], objects);
	EnableWindow(g->c[IdSettlements], objects && save);
	EnableWindow(g->c[IdGrass], objects);
	EnableWindow(g->c[IdAtlas], objects);
	EnableWindow(g->c[IdDetail], objects && checked(IdGenerated));
	for (int id : {IdDebris, IdCarpet, IdDensity, IdThickness, IdHeight, IdDensityText, IdThicknessText, IdHeightText})
		EnableWindow(g->c[id], grass);
}

void appendLog(const std::wstring& line)
{
	HWND e = g->c[IdLog];
	const int n = GetWindowTextLengthW(e);
	SendMessageW(e, EM_SETSEL, n, n);
	SendMessageW(e, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>((line + L"\r\n").c_str()));
}

void startBuild()
{
	if (g->running)
		return;
	saveSettings();
	ToolOptions o = g->defaults;
	o.noTerrain = !checked(IdTerrain);
	o.noObjects = !checked(IdObjects);
	o.noGenerated = !checked(IdGenerated);
	o.noSave = !checked(IdSave);
	o.noSettlements = !checked(IdSettlements);
	o.noGrass = !checked(IdGrass);
	o.grassDebris = checked(IdDebris);
	o.noCarpet = !checked(IdCarpet);
	o.lodDetail = std::clamp(static_cast<int>(SendMessageW(g->c[IdDetail], CB_GETCURSEL, 0, 0)), 0, 3);
	o.atlasTile = kAtlasTile[std::clamp(static_cast<int>(SendMessageW(g->c[IdAtlas], CB_GETCURSEL, 0, 0)), 0, static_cast<int>(kAtlasTile.size()) - 1)];
	o.grassSpacing = kSpacing[std::clamp(slider(IdDensity), 0, 4)];
	o.grassFullness = kFullness[std::clamp(slider(IdThickness), 0, 5)];
	o.grassHeight = kHeight[std::clamp(slider(IdHeight), 0, 6)];
	const int test = testChoice();
	o.canary = test == 1;
	o.canaryGenerated = test == 2;
	o.canaryBuilt = test == 3;
	o.canaryGrass = test == 4;
	const char* name = o.canary ? "EasyLODF4 Canary" : o.canaryGenerated ? "EasyLODF4 Canary Generated" : o.canaryBuilt ? "EasyLODF4 Canary Settlements"
		: o.canaryGrass ? "EasyLODF4 Canary Grass" : "EasyLODF4 Output";
	o.out = g->exeDir / name;
	o.zip = g->exeDir / (std::string(name) + ".zip");
	g->lastZip = o.zip;
	o.full = checked(IdFull);
	if (const std::wstring mod = modFolderText(); !mod.empty() && test == 0) {
		// update the installed mod in place: no zip to install again
		o.out = std::filesystem::path(mod);
		o.noZip = true;
		g->lastZip.clear();
	}
	g->lastOut = o.out;
	SetWindowTextW(g->c[IdLog], L"");
	EnableWindow(g->c[IdBuild], FALSE);
	SetWindowTextW(g->c[IdBuild], L"Building...");
	g->running = true;
	if (g->worker.joinable())
		g->worker.join();
	HWND wnd = g->wnd;
	g->worker = std::thread([o, wnd] {
		int rc = 1;
		try {
			rc = g->build(o, [wnd](const std::string& s) { PostMessageW(wnd, WmLog, 0, reinterpret_cast<LPARAM>(new std::wstring(widen(s)))); });
		} catch (const std::exception& e) {
			PostMessageW(wnd, WmLog, 0, reinterpret_cast<LPARAM>(new std::wstring(widen(std::string("error: ") + e.what()))));
		}
		PostMessageW(wnd, WmDone, static_cast<WPARAM>(rc), 0);
	});
}

HWND add(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id)
{
	HWND hw = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, g->px(x), g->px(y), g->px(w), g->px(h), g->wnd,
		reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
	SendMessageW(hw, WM_SETFONT, reinterpret_cast<WPARAM>(g->font), TRUE);
	if (id > 0)
		g->c[id] = hw;
	return hw;
}

HWND check(const wchar_t* text, int x, int y, int w, int id, int on)
{
	HWND hw = add(L"BUTTON", text, BS_AUTOCHECKBOX | WS_TABSTOP, x, y, w, 22, id);
	SendMessageW(hw, BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0);
	return hw;
}

HWND trackbar(int x, int y, int w, int id, int stops, int pos)
{
	HWND hw = add(TRACKBAR_CLASSW, L"", TBS_AUTOTICKS | TBS_HORZ | WS_TABSTOP, x, y, w, 28, id);
	SendMessageW(hw, TBM_SETRANGE, TRUE, MAKELPARAM(0, stops - 1));
	SendMessageW(hw, TBM_SETPOS, TRUE, std::clamp(pos, 0, stops - 1));
	return hw;
}

void createControls()
{
	const auto s = loadSettings();
	add(L"BUTTON", L"What to build", BS_GROUPBOX, 10, 8, 660, 200, -1);
	check(L"Terrain LOD", 24, 28, 150, IdTerrain, s.at("terrain"));
	check(L"Object LOD", 184, 28, 150, IdObjects, s.at("objects"));
	check(L"LOD for large objects without one", 344, 28, 310, IdGenerated, s.at("generated"));
	check(L"Follow my newest save (quest state, scrapping)", 24, 52, 320, IdSave, s.at("save"));
	check(L"My settlement builds (from the save)", 344, 52, 310, IdSettlements, s.at("settlements"));
	add(L"STATIC", L"Object texture sheet:", 0, 24, 80, 140, 20, -1);
	HWND atlas = add(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, 168, 76, 330, 200, IdAtlas);
	for (const wchar_t* t : kAtlasName)
		SendMessageW(atlas, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(t));
	SendMessageW(atlas, CB_SETCURSEL, std::clamp(s.at("atlas"), 0, static_cast<int>(kAtlasName.size()) - 1), 0);
	add(L"STATIC", L"Large object detail:", 0, 24, 108, 140, 20, -1);
	HWND detail = add(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, 168, 104, 420, 200, IdDetail);
	for (const wchar_t* t : kDetailName)
		SendMessageW(detail, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(t));
	SendMessageW(detail, CB_SETCURSEL, std::clamp(s.at("detail"), 0, 3), 0);
	add(L"STATIC", L"Install the .zip it makes in Vortex, with priority over other LOD mods.", 0, 24, 132, 640, 18, -1);
	add(L"STATIC", L"Update the installed mod's folder (only what changed is rebuilt, no zip to install again):", 0, 24, 152, 640, 18, -1);
	add(L"EDIT", g->modFolder.c_str(), ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP, 24, 172, 450, 22, IdModFolder);
	add(L"BUTTON", L"Browse...", WS_TABSTOP, 480, 171, 80, 24, IdBrowse);
	check(L"Rebuild all", 570, 172, 95, IdFull, 0);

	add(L"BUTTON", L"Grass", BS_GROUPBOX, 10, 216, 660, 196, -1);
	check(L"Grass billboards in the nearest LOD", 24, 236, 300, IdGrass, s.at("grass"));
	check(L"Include rubble and debris kinds", 344, 236, 310, IdDebris, s.at("debris"));
	check(L"Grass carpet on the ground under thick grass", 24, 258, 330, IdCarpet, s.at("carpet"));
	add(L"STATIC", L"Density:", 0, 24, 294, 80, 20, -1);
	trackbar(104, 290, 260, IdDensity, 5, s.at("density"));
	add(L"STATIC", L"", 0, 372, 294, 290, 20, IdDensityText);
	add(L"STATIC", L"Thickness:", 0, 24, 328, 80, 20, -1);
	trackbar(104, 324, 260, IdThickness, 6, s.at("thickness"));
	add(L"STATIC", L"", 0, 372, 328, 290, 20, IdThicknessText);
	add(L"STATIC", L"Height:", 0, 24, 362, 80, 20, -1);
	trackbar(104, 358, 260, IdHeight, 7, s.at("height"));
	add(L"STATIC", L"", 0, 372, 362, 290, 20, IdHeightText);
	add(L"STATIC", L"Denser and thicker grass looks fuller, but makes bigger files and costs frame rate.", 0, 24, 390, 630, 18, -1);

	HWND combo = add(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, 10, 424, 330, 200, IdTest);
	for (const wchar_t* t : kTests)
		SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(t));
	SendMessageW(combo, CB_SETCURSEL, std::clamp(s.at("test"), 0, static_cast<int>(kTests.size()) - 1), 0);
	add(L"BUTTON", L"Build LOD", BS_DEFPUSHBUTTON | WS_TABSTOP, 350, 422, 150, 28, IdBuild);
	add(L"BUTTON", L"Open output folder", WS_TABSTOP, 510, 422, 160, 28, IdOpen);
	HWND log = add(L"EDIT", L"", ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL | WS_BORDER, 10, 460, 660, 260, IdLog);
	SendMessageW(log, EM_SETLIMITTEXT, 8 * 1024 * 1024, 0);
	updateLabels();
}

LRESULT CALLBACK proc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_CREATE:
		g->wnd = wnd;
		createControls();
		return 0;
	case WM_SIZE: {
		const int w = LOWORD(lp), h = HIWORD(lp);
		if (HWND log = g->c[IdLog])
			MoveWindow(log, g->px(10), g->px(460), std::max(g->px(100), w - g->px(20)), std::max(g->px(60), h - g->px(470)), TRUE);
		return 0;
	}
	case WM_GETMINMAXINFO: {
		auto* mm = reinterpret_cast<MINMAXINFO*>(lp);
		mm->ptMinTrackSize = {g->px(700), g->px(650)};
		return 0;
	}
	case WM_HSCROLL:
		updateLabels();
		return 0;
	case WM_COMMAND: {
		const int id = LOWORD(wp);
		if (id == IdBuild)
			startBuild();
		else if (id == IdOpen)
			ShellExecuteW(wnd, L"open", (g->lastOut.empty() ? g->exeDir : g->lastOut).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
		else if (id == IdBrowse) {
			if (const std::wstring f = pickFolder(wnd); !f.empty())
				SetWindowTextW(g->c[IdModFolder], f.c_str());
		}
		else if (id == IdObjects || id == IdGrass || id == IdSave || id == IdGenerated)
			updateLabels();
		return 0;
	}
	case WmLog: {
		std::unique_ptr<std::wstring> line(reinterpret_cast<std::wstring*>(lp));
		appendLog(*line);
		return 0;
	}
	case WmDone: {
		g->running = false;
		if (g->worker.joinable())
			g->worker.join();
		EnableWindow(g->c[IdBuild], TRUE);
		SetWindowTextW(g->c[IdBuild], L"Build LOD");
		if (wp == 0 && g->lastZip.empty())
			appendLog(L"\r\nDone: the mod folder is up to date.");
		else if (wp == 0)
			appendLog(L"\r\nDone. Install " + g->lastZip.filename().wstring() + L" in Vortex (drag it onto the Mods page), or use Open output folder.");
		else
			appendLog(L"\r\nThe build stopped with an error (see above).");
		return 0;
	}
	case WM_CLOSE:
		if (g->running && MessageBoxW(wnd, L"A build is still running. Quit anyway?", L"EasyLODF4", MB_YESNO | MB_ICONQUESTION) != IDYES)
			return 0;
		saveSettings();
		DestroyWindow(wnd);
		return 0;
	case WM_DESTROY:
		PostQuitMessage(0);
		return 0;
	}
	return DefWindowProcW(wnd, msg, wp, lp);
}

}

int runGui(const ToolOptions& defaults, const std::filesystem::path& exeDir,
	const std::function<int(const ToolOptions&, const std::function<void(const std::string&)>&)>& build)
{
	State state;
	state.defaults = defaults;
	state.exeDir = exeDir;
	state.build = build;
	g = &state;

	INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_BAR_CLASSES | ICC_STANDARD_CLASSES};
	InitCommonControlsEx(&icc);
	if (HDC dc = GetDC(nullptr)) {
		state.dpi = GetDeviceCaps(dc, LOGPIXELSY);
		ReleaseDC(nullptr, dc);
	}
	NONCLIENTMETRICSW ncm{};
	ncm.cbSize = sizeof(ncm);
	SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
	state.font = CreateFontIndirectW(&ncm.lfMessageFont);

	WNDCLASSEXW wc{};
	wc.cbSize = sizeof(wc);
	wc.lpfnWndProc = proc;
	wc.hInstance = GetModuleHandleW(nullptr);
	wc.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
	wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
	wc.lpszClassName = L"EasyLODF4Window";
	wc.hIcon = static_cast<HICON>(LoadImageW(wc.hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0));
	wc.hIconSm = static_cast<HICON>(LoadImageW(wc.hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
	RegisterClassExW(&wc);
	RECT r{0, 0, state.px(680), state.px(732)};
	AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
	HWND wnd = CreateWindowExW(WS_EX_CONTROLPARENT, wc.lpszClassName, L"EasyLODF4 - Fallout 4 LOD generator", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
		r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
	if (!wnd)
		return 1;
	ShowWindow(wnd, SW_SHOWNORMAL);
	UpdateWindow(wnd);
	MSG m;
	while (GetMessageW(&m, nullptr, 0, 0) > 0) {
		if (!IsDialogMessageW(wnd, &m)) {
			TranslateMessage(&m);
			DispatchMessageW(&m);
		}
	}
	if (state.running)
		ExitProcess(0);  // quit while building: end with it (the worker still uses this state)
	if (state.worker.joinable())
		state.worker.join();
	if (state.font)
		DeleteObject(state.font);
	g = nullptr;
	return 0;
}

}
