// D10 T01 section 2: Recto.exe is a plain Win32 host on recto-ui. These tests
// read the project, the two manifests and the tracked tree, check the built
// Recto.exe, and launch it. Every check runs on the real file and on a planted
// copy that must fail, so none of them can pass by matching nothing.
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <recto/ui/application.h>

#include "test_support.h"
#include "ui_test.h"

#include <windows.h>
#include <objidl.h>
#include <wrl/client.h>
#include <xmllite.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;

namespace {

// ---------------------------------------------------------------------------
// Text and XML helpers

std::string narrow(std::wstring_view text)
{
	if (text.empty()) {
		return {};
	}
	const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
	std::string out(static_cast<size_t>(size), '\0');
	WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
	return out;
}

std::string read_text(const fs::path& path)
{
	const std::vector<uint8_t> bytes = recto::test::read_file_bytes(path);
	return std::string(bytes.begin(), bytes.end());
}

std::string ascii_lower(std::string_view text)
{
	std::string out(text);
	std::transform(out.begin(), out.end(), out.begin(), [](char c) {
		return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
	});
	return out;
}

std::wstring trimmed(std::wstring_view text)
{
	const size_t first = text.find_first_not_of(L" \t\r\n");
	if (first == std::wstring_view::npos) {
		return {};
	}
	const size_t last = text.find_last_not_of(L" \t\r\n");
	return std::wstring(text.substr(first, last - first + 1));
}

// One element as XmlLite reads it: namespace-aware, so a prefix the manifest
// tool rewrites still matches, and blind to comments, so a comment that names
// a forbidden property is not mistaken for one.
struct XmlElement {
	std::wstring ns;
	std::wstring name;
	std::map<std::wstring, std::wstring> attributes; // local name -> value
	std::wstring text;                               // direct character data
};

void check_hr(HRESULT hr, const char* step)
{
	if (FAILED(hr)) {
		throw std::runtime_error(std::string(step) + " failed");
	}
}

std::vector<XmlElement> parse_xml(std::string_view utf8)
{
	const HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, utf8.size());
	if (memory == nullptr) {
		throw std::runtime_error("GlobalAlloc failed");
	}
	void* data = GlobalLock(memory);
	if (data == nullptr) {
		GlobalFree(memory);
		throw std::runtime_error("GlobalLock failed");
	}
	if (!utf8.empty()) {
		std::memcpy(data, utf8.data(), utf8.size());
	}
	GlobalUnlock(memory);
	ComPtr<IStream> stream;
	if (FAILED(CreateStreamOnHGlobal(memory, TRUE, &stream))) {
		GlobalFree(memory);
		throw std::runtime_error("CreateStreamOnHGlobal failed");
	}
	ComPtr<IXmlReader> reader;
	check_hr(CreateXmlReader(__uuidof(IXmlReader), reinterpret_cast<void**>(reader.GetAddressOf()), nullptr), "CreateXmlReader");
	check_hr(reader->SetProperty(XmlReaderProperty_DtdProcessing, DtdProcessing_Prohibit), "SetProperty");
	check_hr(reader->SetInput(stream.Get()), "SetInput");

	std::vector<XmlElement> elements;
	std::vector<size_t> open;
	XmlNodeType type{};
	HRESULT hr = S_OK;
	while ((hr = reader->Read(&type)) == S_OK) {
		const wchar_t* value = nullptr;
		switch (type) {
		case XmlNodeType_Element: {
			XmlElement element;
			check_hr(reader->GetLocalName(&value, nullptr), "GetLocalName");
			element.name = value;
			check_hr(reader->GetNamespaceUri(&value, nullptr), "GetNamespaceUri");
			element.ns = value;
			const bool empty = reader->IsEmptyElement() != FALSE;
			for (HRESULT at = reader->MoveToFirstAttribute(); at == S_OK; at = reader->MoveToNextAttribute()) {
				if (reader->IsDefault() != FALSE) {
					continue;
				}
				const wchar_t* attribute_ns = nullptr;
				check_hr(reader->GetNamespaceUri(&attribute_ns, nullptr), "GetNamespaceUri");
				if (std::wstring_view(attribute_ns) == L"http://www.w3.org/2000/xmlns/") {
					continue;
				}
				const wchar_t* name = nullptr;
				check_hr(reader->GetLocalName(&name, nullptr), "GetLocalName");
				check_hr(reader->GetValue(&value, nullptr), "GetValue");
				element.attributes[name ? name : L""] = value ? value : L"";
			}
			reader->MoveToElement();
			elements.push_back(std::move(element));
			if (!empty) {
				open.push_back(elements.size() - 1);
			}
			break;
		}
		case XmlNodeType_Text:
		case XmlNodeType_CDATA:
			check_hr(reader->GetValue(&value, nullptr), "GetValue");
			if (!open.empty() && value != nullptr) {
				elements[open.back()].text += value;
			}
			break;
		case XmlNodeType_EndElement:
			if (!open.empty()) {
				open.pop_back();
			}
			break;
		default:
			break;
		}
	}
	if (FAILED(hr)) {
		throw std::runtime_error("the XML does not parse");
	}
	return elements;
}

std::wstring attribute(const XmlElement& element, std::wstring_view name)
{
	const auto found = element.attributes.find(std::wstring(name));
	return found == element.attributes.end() ? std::wstring() : found->second;
}

// Inserts `text` before the last occurrence of `marker` (a planted copy).
std::string plant_before(std::string text, std::string_view marker, std::string_view planted)
{
	const size_t at = text.rfind(marker);
	if (at == std::string::npos) {
		throw std::runtime_error("plant marker not found");
	}
	text.insert(at, planted);
	return text;
}

std::string replace_once(std::string text, std::string_view from, std::string_view to)
{
	const size_t at = text.find(from);
	if (at == std::string::npos) {
		throw std::runtime_error("replace target not found");
	}
	text.replace(at, from.size(), to);
	return text;
}

std::string describe(const std::vector<std::string>& findings)
{
	std::string text;
	for (const std::string& finding : findings) {
		text += finding + "\n";
	}
	return text;
}

bool has(const std::vector<std::string>& findings, std::string_view needle)
{
	return std::any_of(findings.begin(), findings.end(), [&](const std::string& f) { return f.find(needle) != std::string::npos; });
}

// ---------------------------------------------------------------------------
// The checks

const fs::path& app_dir()
{
	static const fs::path dir = recto::test::repo_root() / "src" / "app";
	return dir;
}

// app.manifest: per-monitor v2 DPI first, long paths, UTF-8, the Windows 10
// and 11 supported-OS entry, and no common-controls dependency.
std::vector<std::string> manifest_findings(std::string_view text)
{
	constexpr std::wstring_view k2016 = L"http://schemas.microsoft.com/SMI/2016/WindowsSettings";
	constexpr std::wstring_view k2019 = L"http://schemas.microsoft.com/SMI/2019/WindowsSettings";
	std::vector<std::string> findings;
	bool dpi = false;
	bool long_paths = false;
	bool utf8 = false;
	bool supported_os = false;
	for (const XmlElement& element : parse_xml(text)) {
		const std::wstring value = trimmed(element.text);
		if (element.name == L"dpiAwareness" && element.ns == k2016) {
			// Windows takes the first value it recognises in this list.
			const std::wstring first = trimmed(value.substr(0, value.find(L',')));
			dpi = _wcsicmp(first.c_str(), L"PerMonitorV2") == 0;
		} else if (element.name == L"longPathAware" && element.ns == k2016) {
			long_paths = _wcsicmp(value.c_str(), L"true") == 0;
		} else if (element.name == L"activeCodePage" && element.ns == k2019) {
			utf8 = _wcsicmp(value.c_str(), L"UTF-8") == 0;
		} else if (element.name == L"supportedOS") {
			supported_os = supported_os || _wcsicmp(attribute(element, L"Id").c_str(), L"{8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a}") == 0;
		} else if (element.name == L"assemblyIdentity" && _wcsicmp(attribute(element, L"name").c_str(), L"Microsoft.Windows.Common-Controls") == 0) {
			findings.push_back("a common-controls dependency: recto-ui draws its own controls");
		}
	}
	if (!dpi) {
		findings.push_back("dpiAwareness does not lead with PerMonitorV2");
	}
	if (!long_paths) {
		findings.push_back("longPathAware is not true");
	}
	if (!utf8) {
		findings.push_back("activeCodePage is not UTF-8");
	}
	if (!supported_os) {
		findings.push_back("no Windows 10 and 11 supportedOS entry");
	}
	return findings;
}

// Package.appxmanifest: a full-trust Win32 desktop app with no framework
// package, launching Recto.exe, with every logo it names present on disk.
std::vector<std::string> appx_findings(std::string_view text, const fs::path& assets_root)
{
	std::vector<std::string> findings;
	if (text.find("$target") != std::string_view::npos) {
		findings.push_back("a $target token from the removed packaging build");
	}
	bool full_trust = false;
	bool application = false;
	bool desktop = false;
	for (const XmlElement& element : parse_xml(text)) {
		if (element.name == L"PackageDependency") {
			findings.push_back("PackageDependency " + narrow(attribute(element, L"Name")));
		} else if (element.name == L"Capability" && attribute(element, L"Name") == L"runFullTrust") {
			full_trust = true;
		} else if (element.name == L"TargetDeviceFamily") {
			desktop = desktop || attribute(element, L"Name") == L"Windows.Desktop";
		} else if (element.name == L"Application") {
			application = true;
			if (attribute(element, L"Executable") != L"Recto.exe") {
				findings.push_back("Application Executable is " + narrow(attribute(element, L"Executable")));
			}
			if (attribute(element, L"EntryPoint") != L"Windows.FullTrustApplication") {
				findings.push_back("Application EntryPoint is " + narrow(attribute(element, L"EntryPoint")));
			}
		}
		std::vector<std::wstring> assets;
		if (element.name == L"Logo") {
			assets.push_back(trimmed(element.text));
		}
		for (const auto& [name, value] : element.attributes) {
			if (value.starts_with(L"Assets\\")) {
				assets.push_back(value);
			}
		}
		for (const std::wstring& asset : assets) {
			if (!fs::exists(assets_root / asset)) {
				findings.push_back("missing asset " + narrow(asset));
			}
		}
	}
	if (!full_trust) {
		findings.push_back("no runFullTrust capability");
	}
	if (!application) {
		findings.push_back("no Application element");
	}
	if (!desktop) {
		findings.push_back("no Windows.Desktop target device family");
	}
	return findings;
}

const std::set<std::wstring>& packaging_only_properties()
{
	// What made the scaffold a WinUI packaged app; none of it belongs in a plain
	// Win32 project.
	static const std::set<std::wstring> names = {L"ApplicationType", L"ApplicationTypeRevision", L"AppxPackage",
		L"AppContainerApplication", L"UseWinUI", L"EnableMsixTooling", L"MinimalCoreWin", L"WindowsAppSDKSelfContained",
		L"WindowsPackageType", L"NuGetTargetMoniker", L"NuGetTargetPlatformIdentifier", L"NuGetTargetPlatformVersion",
		L"RuntimeIdentifiers", L"CppWinRTOptimized", L"CppWinRTRootNamespaceAutoMerge", L"CppWinRTGenerateWindowsMetadata",
		L"DesktopCompatible", L"GenerateWindowsMetadata", L"Midl", L"Page", L"ApplicationDefinition", L"AppxManifest",
		L"Image", L"PRIResource"};
	return names;
}

// Recto.vcxproj: a Win32 Application on the Windows subsystem that builds
// main.cpp, references recto-ui and keeps Package.appxmanifest as a None item.
std::vector<std::string> project_findings(std::string_view text)
{
	std::vector<std::string> findings;
	bool application = false;
	bool windows_subsystem = false;
	bool main_cpp = false;
	bool references_ui = false;
	bool appx_is_none = false;
	for (const XmlElement& element : parse_xml(text)) {
		const std::wstring include = attribute(element, L"Include");
		if (packaging_only_properties().contains(element.name)) {
			findings.push_back("packaging element " + narrow(element.name));
		} else if (element.name == L"ConfigurationType") {
			if (trimmed(element.text) == L"Application") {
				application = true;
			} else {
				findings.push_back("ConfigurationType " + narrow(trimmed(element.text)));
			}
		} else if (element.name == L"SubSystem") {
			windows_subsystem = trimmed(element.text) == L"Windows";
		} else if (element.name == L"ClCompile") {
			const std::string lower = ascii_lower(narrow(include));
			if (lower.find("module.g.cpp") != std::string::npos || lower.find(".xaml") != std::string::npos) {
				findings.push_back("generated XAML source " + narrow(include));
			}
			main_cpp = main_cpp || include == L"main.cpp";
		} else if (element.name == L"ProjectReference") {
			references_ui = references_ui || include.ends_with(L"recto-ui.vcxproj");
		} else if (element.name == L"None") {
			appx_is_none = appx_is_none || include == L"Package.appxmanifest";
		}
	}
	if (!application) {
		findings.push_back("not an Application");
	}
	if (!windows_subsystem) {
		findings.push_back("not on the Windows subsystem");
	}
	if (!main_cpp) {
		findings.push_back("main.cpp is not compiled");
	}
	if (!references_ui) {
		findings.push_back("no ProjectReference to recto-ui");
	}
	if (!appx_is_none) {
		findings.push_back("Package.appxmanifest is not a None item");
	}
	return findings;
}

// The NuGet packages Recto.vcxproj restores: exactly the two toolchain pins.
std::vector<std::string> package_findings(std::string_view text)
{
	std::set<std::wstring> packages;
	for (const XmlElement& element : parse_xml(text)) {
		if (element.name == L"PackageReference") {
			packages.insert(attribute(element, L"Include"));
		}
	}
	const std::set<std::wstring> expected = {L"Microsoft.Windows.CppWinRT", L"Microsoft.Windows.SDK.BuildTools"};
	std::vector<std::string> findings;
	for (const std::wstring& package : packages) {
		if (!expected.contains(package)) {
			findings.push_back("unexpected package " + narrow(package));
		}
	}
	for (const std::wstring& package : expected) {
		if (!packages.contains(package)) {
			findings.push_back("missing package " + narrow(package));
		}
	}
	return findings;
}

// ---------------------------------------------------------------------------
// The residue scan

// Dated history keeps its words: the plan, the specs, the review records, the
// TODO tree and the rejected design explorations.
constexpr std::array<std::string_view, 6> kHistoryPrefixes = {"docs/plans/", "docs/specs/", "docs/reviews/", "docs/phase-runs/", "todo/", "design/mockups/"};

struct Allowed {
	std::string_view path;
	std::string_view reason;
};

// Each file allowed to name the retired stack, and why. A new entry needs a
// reason a reviewer accepts.
constexpr std::array<Allowed, 6> kAllowed = {{
	{"design/SPEC.md", "names WinUI 3 as the Fluent look recto-ui reproduces"},
	{"tests/recto-tests/ui_project_tests.cpp", "the Ui.Project.NoWinRtUiTypes guard tokens"},
	{"tests/recto-tests/ui_app_tests.cpp", "this guard's own tokens"},
	{"tests/scripts/test_merge_prs.py", "the refused winui/ pin branch regression case"},
	{"scripts/design-lint.py", "Conclave-SDK generic design-lint kit supports XAML alongside C++"},
	{"scripts/tests/test_design_lint.py", "Conclave-SDK generic design-lint kit test suite"},
}};

constexpr std::array<std::string_view, 7> kResidueTokens = {
	"winui", "windowsappsdk", "windows app sdk", "microsoft.ui", "microsoft::ui", "xaml", "webview2"};

// Findings for `listed` (repository-relative, forward slashes) under `root`.
std::vector<std::string> residue_findings(const fs::path& root, const std::vector<std::string>& listed)
{
	std::vector<std::string> findings;
	for (const std::string& path : listed) {
		if (std::any_of(kHistoryPrefixes.begin(), kHistoryPrefixes.end(), [&](std::string_view p) { return path.starts_with(p); }) ||
			std::any_of(kAllowed.begin(), kAllowed.end(), [&](const Allowed& a) { return path == a.path; })) {
			continue;
		}
		const fs::path file = root / fs::path(std::u8string(path.begin(), path.end()));
		if (!fs::is_regular_file(recto::test::to_long_path(file))) {
			continue; // listed but deleted in the working tree
		}
		const std::string lower_path = ascii_lower(path);
		if (lower_path.ends_with(".xaml") || lower_path.find("winui") != std::string::npos) {
			findings.push_back(path + " (path)");
		}
		const std::string text = read_text(file);
		// Git's own binary test: a NUL byte in the first 8000 bytes.
		if (text.substr(0, 8000).find('\0') != std::string::npos) {
			continue;
		}
		const std::string lower = ascii_lower(text);
		size_t line = 1;
		size_t start = 0;
		while (start <= lower.size()) {
			const size_t end = std::min(lower.find('\n', start), lower.size());
			const std::string_view row(lower.data() + start, end - start);
			for (const std::string_view token : kResidueTokens) {
				if (row.find(token) != std::string_view::npos) {
					findings.push_back(path + ":" + std::to_string(line) + " " + std::string(token));
				}
			}
			start = end + 1;
			++line;
		}
	}
	return findings;
}

// ---------------------------------------------------------------------------
// Processes

class Process {
public:
	Process() = default;
	Process(const Process&) = delete;
	Process& operator=(const Process&) = delete;
	~Process()
	{
		if (info_.hProcess != nullptr) {
			if (WaitForSingleObject(info_.hProcess, 0) == WAIT_TIMEOUT) {
				TerminateProcess(info_.hProcess, 99);
				WaitForSingleObject(info_.hProcess, 5000);
			}
			CloseHandle(info_.hProcess);
			CloseHandle(info_.hThread);
		}
	}
	PROCESS_INFORMATION& info() noexcept { return info_; }
	// The exit code, or nothing when the process is still running after `ms`.
	std::optional<DWORD> wait(DWORD ms) const
	{
		if (WaitForSingleObject(info_.hProcess, ms) != WAIT_OBJECT_0) {
			return std::nullopt;
		}
		DWORD code = 0;
		GetExitCodeProcess(info_.hProcess, &code);
		return code;
	}

private:
	PROCESS_INFORMATION info_{};
};

// `git ls-files` in `root`: tracked files plus untracked ones that are not
// ignored, so residue is caught before it is committed.
std::vector<std::string> git_listing(const fs::path& root)
{
	SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
	HANDLE read_end = nullptr;
	HANDLE write_end = nullptr;
	if (CreatePipe(&read_end, &write_end, &inherit, 0) == FALSE) {
		throw std::runtime_error("CreatePipe failed");
	}
	SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);
	const HANDLE null_device = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);
	STARTUPINFOW startup{};
	startup.cb = sizeof(startup);
	startup.dwFlags = STARTF_USESTDHANDLES;
	startup.hStdOutput = write_end;
	startup.hStdError = null_device;
	std::wstring command = L"git ls-files -z --cached --others --exclude-standard";
	Process git;
	const BOOL started = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
		root.c_str(), &startup, &git.info());
	CloseHandle(write_end);
	CloseHandle(null_device);
	if (started == FALSE) {
		CloseHandle(read_end);
		throw std::runtime_error("git could not be started; the residue scan needs git on PATH");
	}
	// Drained on its own thread, so a git that stalls cannot hold the test past
	// its deadline; at the deadline Process's destructor terminates and reaps it.
	std::string output;
	std::thread reader([&] {
		std::vector<char> buffer(65536);
		DWORD got = 0;
		while (ReadFile(read_end, buffer.data(), static_cast<DWORD>(buffer.size()), &got, nullptr) != FALSE && got > 0) {
			output.append(buffer.data(), got);
		}
	});
	const std::optional<DWORD> code = git.wait(60000);
	if (!code.has_value()) {
		TerminateProcess(git.info().hProcess, 124);
		WaitForSingleObject(git.info().hProcess, INFINITE);
	}
	reader.join();
	CloseHandle(read_end);
	if (!code.has_value()) {
		throw std::runtime_error("git ls-files was still running after 60 s and was terminated");
	}
	if (*code != 0) {
		throw std::runtime_error("git ls-files failed");
	}
	std::vector<std::string> paths;
	size_t start = 0;
	while (start < output.size()) {
		const size_t end = output.find('\0', start);
		paths.push_back(output.substr(start, (end == std::string::npos ? output.size() : end) - start));
		start = end == std::string::npos ? output.size() : end + 1;
	}
	return paths;
}

// Recto.exe from the same build as this test binary:
// build\bin\<platform>\<configuration>\Recto\Recto.exe beside ...\recto-tests\.
fs::path recto_exe()
{
	std::wstring self(MAX_PATH, L'\0');
	for (;;) {
		const DWORD length = GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size()));
		if (length < self.size()) {
			self.resize(length);
			break;
		}
		self.resize(self.size() * 2);
	}
	return fs::path(self).parent_path().parent_path() / "Recto" / "Recto.exe";
}

// `show` is the SW_ value Recto.exe receives as its wWinMain show command;
// SW_SHOWNOACTIVATE shows it, so it paints, without taking focus from the
// person at the desk.
// `desktop` names the desktop (station\desktop) the process starts on; empty
// keeps this process's own.
void launch(Process& process, const fs::path& exe, std::wstring_view arguments, WORD show = SW_SHOWNOACTIVATE,
	const wchar_t* desktop = nullptr)
{
	std::wstring command = L"\"" + exe.wstring() + L"\"";
	if (!arguments.empty()) {
		command += L" ";
		command += arguments;
	}
	STARTUPINFOW startup{};
	startup.cb = sizeof(startup);
	startup.dwFlags = STARTF_USESHOWWINDOW;
	startup.wShowWindow = show;
	startup.lpDesktop = const_cast<wchar_t*>(desktop);
	ASSERT_NE(CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, exe.parent_path().c_str(),
				  &startup, &process.info()),
		FALSE)
		<< "could not start " << exe.string();
}

// True when this test process sits on the desktop that receives user input on
// a visible window station. A locked workstation or a run on a non-interactive
// desktop is not a place a frame can be presented, so the launch tests skip
// there with the reason instead of failing.
bool own_desktop_is_displayed()
{
	BOOL receives_input = FALSE;
	DWORD needed = 0;
	if (GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_IO, &receives_input, sizeof(receives_input), &needed) ==
			FALSE ||
		receives_input == FALSE) {
		return false;
	}
	USEROBJECTFLAGS flags{};
	return GetUserObjectInformationW(GetProcessWindowStation(), UOI_FLAGS, &flags, sizeof(flags), &needed) != FALSE &&
		(flags.dwFlags & WSF_VISIBLE) != 0;
}

struct WindowSearch {
	DWORD process_id;
	HWND found;
};

BOOL CALLBACK find_visible_window(HWND window, LPARAM lparam)
{
	auto* search = reinterpret_cast<WindowSearch*>(lparam);
	DWORD owner = 0;
	GetWindowThreadProcessId(window, &owner);
	if (owner == search->process_id && IsWindowVisible(window) != FALSE && GetWindow(window, GW_OWNER) == nullptr) {
		search->found = window;
		return FALSE;
	}
	return TRUE;
}

struct ClassSearch {
	const wchar_t* class_name;
	DWORD process_id;
	HWND found;
};

BOOL CALLBACK find_class_window(HWND window, LPARAM lparam)
{
	auto* search = reinterpret_cast<ClassSearch*>(lparam);
	DWORD owner = 0;
	GetWindowThreadProcessId(window, &owner);
	wchar_t name[256]{};
	if (owner == search->process_id && GetClassNameW(window, name, static_cast<int>(std::size(name))) > 0 &&
		std::wstring_view(name) == search->class_name) {
		search->found = window;
		return FALSE;
	}
	return TRUE;
}

// A top-level window of `class_name` that this process owns, or null. FindWindowW searches the whole desktop, where
// another process's window of the same class would answer for this one.
HWND find_own_window_of_class(const wchar_t* class_name)
{
	ClassSearch search{class_name, GetCurrentProcessId(), nullptr};
	EnumWindows(find_class_window, reinterpret_cast<LPARAM>(&search));
	return search.found;
}

} // namespace

// ---------------------------------------------------------------------------

RECTO_UI_TEST(App, ParsesArguments)
{
	using recto::ui::parse_arguments;
	const std::array<const wchar_t*, 1> flag = {L"--self-test-exit"};
	EXPECT_TRUE(parse_arguments(flag).self_test_exit);
	EXPECT_FALSE(parse_arguments({}).self_test_exit);
	const std::array<const wchar_t*, 2> file_then_flag = {L"C:\\docs\\a.pdf", L"--self-test-exit"};
	EXPECT_TRUE(parse_arguments(file_then_flag).self_test_exit);
	// A quoted path that contains the flag's text is one argument, not the flag.
	const std::array<const wchar_t*, 1> quoted = {L"C:\\x --self-test-exit y.pdf"};
	EXPECT_FALSE(parse_arguments(quoted).self_test_exit);
	const std::array<const wchar_t*, 3> near_misses = {L"--self-test-exit=1", L"--SELF-TEST-EXIT", nullptr};
	EXPECT_FALSE(parse_arguments(near_misses).self_test_exit);
}

RECTO_UI_TEST(App, ManifestDpiAwareness)
{
	const std::string manifest = read_text(app_dir() / "app.manifest");
	const std::vector<std::string> real = manifest_findings(manifest);
	EXPECT_TRUE(real.empty()) << describe(real);

	EXPECT_TRUE(has(manifest_findings(replace_once(manifest, ">PerMonitorV2<", ">PerMonitor, PerMonitorV2<")), "PerMonitorV2"));
	EXPECT_TRUE(has(manifest_findings(replace_once(manifest, ">UTF-8<", ">Legacy<")), "UTF-8"));
	EXPECT_TRUE(has(manifest_findings(replace_once(manifest, ">true</longPathAware>", ">false</longPathAware>")), "longPathAware"));
	EXPECT_TRUE(has(manifest_findings(plant_before(manifest, "</assembly>",
						"<dependency><dependentAssembly><assemblyIdentity type=\"win32\" name=\"Microsoft.Windows.Common-Controls\" "
						"version=\"6.0.0.0\" processorArchitecture=\"*\" publicKeyToken=\"6595b64144ccf1df\" language=\"*\" />"
						"</dependentAssembly></dependency>")),
		"common-controls"));
}

RECTO_UI_TEST(App, ExeEmbedsManifest)
{
	// The XML on disk is not what Windows reads: the manifest the linker embedded
	// in Recto.exe is (resource RT_MANIFEST 1).
	const fs::path exe = recto_exe();
	ASSERT_TRUE(fs::exists(exe)) << exe.string() << " is not built";
	const HMODULE module = LoadLibraryExW(exe.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
	if (module == nullptr) {
		ADD_FAILURE() << "LoadLibraryExW failed for " << exe.string();
		return;
	}
	const HRSRC resource = FindResourceW(module, MAKEINTRESOURCEW(1), RT_MANIFEST);
	if (resource == nullptr) {
		FreeLibrary(module);
		ADD_FAILURE() << "Recto.exe carries no application manifest";
		return;
	}
	const HGLOBAL loaded = LoadResource(module, resource);
	if (loaded == nullptr) {
		FreeLibrary(module);
		ADD_FAILURE() << "LoadResource failed for Recto.exe manifest";
		return;
	}
	const auto* bytes = static_cast<const char*>(LockResource(loaded));
	const DWORD resource_size = SizeofResource(module, resource);
	if (bytes == nullptr || resource_size == 0u) {
		FreeLibrary(module);
		ADD_FAILURE() << "LockResource or SizeofResource failed for Recto.exe manifest";
		return;
	}
	const std::string embedded(bytes, resource_size);
	FreeLibrary(module);
	const std::vector<std::string> findings = manifest_findings(embedded);
	EXPECT_TRUE(findings.empty()) << describe(findings);
}

RECTO_UI_TEST(App, AppxNoFramework)
{
	const std::string appx = read_text(app_dir() / "Package.appxmanifest");
	const std::vector<std::string> real = appx_findings(appx, app_dir());
	EXPECT_TRUE(real.empty()) << describe(real);

	EXPECT_TRUE(has(appx_findings(plant_before(appx, "</Dependencies>",
						"<PackageDependency Name=\"Microsoft.WindowsAppRuntime.2.5\" MinVersion=\"0.0.0.0\" "
						"Publisher=\"CN=Microsoft Corporation, O=Microsoft Corporation, L=Redmond, S=Washington, C=US\" />"),
						app_dir()),
		"PackageDependency"));
	EXPECT_TRUE(has(appx_findings(replace_once(appx, "Executable=\"Recto.exe\"", "Executable=\"$targetnametoken$.exe\""), app_dir()), "$target"));
	EXPECT_TRUE(has(appx_findings(replace_once(appx, "Name=\"runFullTrust\"", "Name=\"internetClient\""), app_dir()), "runFullTrust"));
	EXPECT_TRUE(has(appx_findings(replace_once(appx, "Assets\\Square44x44Logo.png", "Assets\\Gone.png"), app_dir()), "missing asset"));
}

RECTO_UI_TEST(App, NoWindowsAppSdkPackage)
{
	const std::string project = read_text(app_dir() / "Recto.vcxproj");
	const std::vector<std::string> real = package_findings(project);
	EXPECT_TRUE(real.empty()) << describe(real);

	EXPECT_TRUE(has(package_findings(plant_before(project, "</Project>",
						"<ItemGroup><PackageReference Include=\"Microsoft.WindowsAppSDK\" Version=\"2.5.1\" /></ItemGroup>")),
		"unexpected package Microsoft.WindowsAppSDK"));
}

RECTO_UI_TEST(App, ProjectIsPlainWin32)
{
	const std::string project = read_text(app_dir() / "Recto.vcxproj");
	const std::vector<std::string> real = project_findings(project);
	EXPECT_TRUE(real.empty()) << describe(real);

	EXPECT_TRUE(has(project_findings(plant_before(project, "</Project>", "<PropertyGroup><UseWinUI>true</UseWinUI></PropertyGroup>")), "UseWinUI"));
	EXPECT_TRUE(has(project_findings(plant_before(project, "</Project>", "<ItemGroup><Midl Include=\"MainWindow.idl\" /></ItemGroup>")), "Midl"));
	EXPECT_TRUE(has(project_findings(plant_before(project, "</Project>",
						"<ItemGroup><ClCompile Include=\"$(GeneratedFilesDir)module.g.cpp\" /></ItemGroup>")),
		"module.g.cpp"));
	// A comment naming a property is not the property.
	EXPECT_TRUE(project_findings(plant_before(project, "</Project>", "<!-- <UseWinUI>true</UseWinUI> -->")).empty());
}

RECTO_UI_TEST(App, NoWinUiResidue)
{
	const fs::path root = recto::test::repo_root();
	const std::vector<std::string> real = residue_findings(root, git_listing(root));
	EXPECT_TRUE(real.empty()) << describe(real);

	// A planted tree: each shape is caught, and history, allowed and binary files are not.
	recto::test::TempDir scratch;
	const auto plant = [&](std::string_view path, std::string_view text) {
		const fs::path file = scratch.path() / fs::path(std::u8string(path.begin(), path.end()));
		fs::create_directories(file.parent_path());
		recto::test::write_file_bytes(file, std::span(reinterpret_cast<const uint8_t*>(text.data()), text.size()));
	};
	plant("src/app/App.xaml", "<Application />\n");
	plant("src/app/Recto.vcxproj", "<PackageReference Include=\"Microsoft.WindowsAppSDK\" />\n");
	plant("NOTICE.md", "ok\n| WebView2 SDK |\n");
	plant("scripts/check-winui-pin.py", "pass\n");
	plant("src/app/pch.h", "#include <winrt/Microsoft.UI.Xaml.h>\n");
	plant("docs/plans/history.md", "WinUI 3 was dropped.\n");
	plant("design/SPEC.md", "reproduces the WinUI 3 controls\n");
	plant("resources/blob.bin", std::string_view("\0winui", 6));
	const std::vector<std::string> listed = {"src/app/App.xaml", "src/app/Recto.vcxproj", "NOTICE.md", "scripts/check-winui-pin.py",
		"src/app/pch.h", "docs/plans/history.md", "design/SPEC.md", "resources/blob.bin", "deleted/in/tree.md"};
	const std::vector<std::string> planted = residue_findings(scratch.path(), listed);
	const std::set<std::string> caught(planted.begin(), planted.end());
	const std::set<std::string> expected = {"src/app/App.xaml (path)", "src/app/Recto.vcxproj:1 windowsappsdk", "NOTICE.md:2 webview2",
		"scripts/check-winui-pin.py (path)", "src/app/pch.h:1 microsoft.ui", "src/app/pch.h:1 xaml"};
	EXPECT_EQ(caught, expected) << describe(planted);
}

RECTO_UI_TEST(App, SelfTestExit)
{
	// Recto.exe --self-test-exit shows its window, waits for the first frame to
	// be presented, checks the DPI awareness and code page the manifest promises,
	// and exits 0 by itself, with no person at the desk.
	const fs::path exe = recto_exe();
	ASSERT_TRUE(fs::exists(exe)) << exe.string() << " is not built";
	if (!own_desktop_is_displayed()) {
		GTEST_SKIP() << "this process is not on the displayed input desktop (locked or non-interactive session)";
	}
	const auto started = std::chrono::steady_clock::now();
	Process process;
	ASSERT_NO_FATAL_FAILURE(launch(process, exe, L"--self-test-exit"));
	const std::optional<DWORD> code = process.wait(5000);
	const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
	ASSERT_TRUE(code.has_value()) << "Recto.exe --self-test-exit was still running after 5 s";
	EXPECT_EQ(*code, static_cast<DWORD>(recto::ui::kExitOk)) << "exit code " << *code
		<< " (1: startup failed, 2: not per-monitor v2 DPI aware, 3: not UTF-8, 4: first frame not presented)";
	::testing::Test::RecordProperty("launch_to_exit_ms", static_cast<int>(elapsed));
	std::printf("Recto.exe --self-test-exit: launch to exit %lld ms\n", static_cast<long long>(elapsed));
}

RECTO_UI_TEST(App, SelfTestVerdict)
{
	// The verdict is a pure function of what the process observed, so every
	// failure shape is proven here, including the ones a healthy machine never
	// produces on demand: a frame that was painted but never presented must not
	// pass.
	using recto::ui::SelfTestFacts;
	using recto::ui::self_test_verdict;
	const SelfTestFacts healthy{true, S_OK, true, CP_UTF8, true, true};
	EXPECT_EQ(self_test_verdict(healthy), recto::ui::kExitOk);

	SelfTestFacts flush_failed = healthy;
	flush_failed.flush_result = DWM_E_COMPOSITIONDISABLED;
	EXPECT_EQ(self_test_verdict(flush_failed), recto::ui::kExitSelfTestPresentation);
	flush_failed.flush_result = E_FAIL;
	EXPECT_EQ(self_test_verdict(flush_failed), recto::ui::kExitSelfTestPresentation);

	SelfTestFacts hidden = healthy;
	hidden.window_visible = false;
	EXPECT_EQ(self_test_verdict(hidden), recto::ui::kExitSelfTestPresentation);

	SelfTestFacts other_desktop = healthy;
	other_desktop.on_input_desktop = false;
	EXPECT_EQ(self_test_verdict(other_desktop), recto::ui::kExitSelfTestPresentation);

	SelfTestFacts cloaked = healthy;
	cloaked.not_cloaked = false;
	EXPECT_EQ(self_test_verdict(cloaked), recto::ui::kExitSelfTestPresentation);

	SelfTestFacts not_v2 = healthy;
	not_v2.per_monitor_v2 = false;
	EXPECT_EQ(self_test_verdict(not_v2), recto::ui::kExitSelfTestDpiAwareness);

	SelfTestFacts ansi = healthy;
	ansi.code_page = 1252;
	EXPECT_EQ(self_test_verdict(ansi), recto::ui::kExitSelfTestCodePage);

	// Presentation is judged first: nothing else means anything without a frame.
	const SelfTestFacts everything_wrong{false, E_FAIL, false, 1252, false, false};
	EXPECT_EQ(self_test_verdict(everything_wrong), recto::ui::kExitSelfTestPresentation);
	// A default-constructed fact set never passes.
	EXPECT_NE(self_test_verdict(SelfTestFacts{}), recto::ui::kExitOk);
}

RECTO_UI_TEST(App, SelfTestIgnoresHiddenShowCommand)
{
	// A launcher that starts Recto.exe hidden or minimised must still get a
	// verdict: a window that never shows never paints, and the self-test would
	// wait for a frame that never comes.
	const fs::path exe = recto_exe();
	ASSERT_TRUE(fs::exists(exe)) << exe.string() << " is not built";
	if (!own_desktop_is_displayed()) {
		GTEST_SKIP() << "this process is not on the displayed input desktop (locked or non-interactive session)";
	}
	for (const WORD show : {static_cast<WORD>(SW_HIDE), static_cast<WORD>(SW_SHOWMINNOACTIVE)}) {
		Process process;
		ASSERT_NO_FATAL_FAILURE(launch(process, exe, L"--self-test-exit", show));
		const std::optional<DWORD> code = process.wait(5000);
		ASSERT_TRUE(code.has_value()) << "show command " << show << ": Recto.exe --self-test-exit was still running after 5 s";
		EXPECT_EQ(*code, static_cast<DWORD>(recto::ui::kExitOk)) << "show command " << show;
	}
}

RECTO_UI_TEST(App, SelfTestFailsOnUndisplayedDesktop)
{
	// A frame painted on a desktop nobody can see was never presented. Start
	// Recto.exe on a desktop made for the test and never switched to: the
	// window is visible by style and DwmFlush succeeds, yet the self-test must
	// report exit 4, not 0.
	const fs::path exe = recto_exe();
	ASSERT_TRUE(fs::exists(exe)) << exe.string() << " is not built";
	wchar_t desktop_name[64]{};
	swprintf_s(desktop_name, L"VellumSelfTest%lu", GetCurrentProcessId());
	const HDESK desktop = CreateDesktopW(desktop_name, nullptr, nullptr, 0, GENERIC_ALL, nullptr);
	ASSERT_NE(desktop, nullptr) << "CreateDesktopW failed: " << GetLastError();
	wchar_t station_name[64]{};
	DWORD needed = 0;
	ASSERT_NE(GetUserObjectInformationW(GetProcessWindowStation(), UOI_NAME, station_name, sizeof(station_name), &needed), FALSE);
	const std::wstring target = std::wstring(station_name) + L"\\" + desktop_name;
	std::optional<DWORD> code;
	{
		Process process;
		launch(process, exe, L"--self-test-exit", SW_SHOWNOACTIVATE, target.c_str());
		if (!::testing::Test::HasFatalFailure()) {
			code = process.wait(5000);
			if (!code.has_value()) {
				TerminateProcess(process.info().hProcess, 124);
				WaitForSingleObject(process.info().hProcess, INFINITE);
			}
		}
	}
	CloseDesktop(desktop);
	ASSERT_TRUE(code.has_value()) << "Recto.exe --self-test-exit on an undisplayed desktop was still running after 5 s";
	EXPECT_EQ(*code, static_cast<DWORD>(recto::ui::kExitSelfTestPresentation)) << "exit code " << *code;
}

RECTO_UI_TEST(App, StartupFailureIsReported)
{
	// A failed startup names the step and the Windows error instead of
	// collapsing to a bare exit code. The class Application::run registers is
	// taken first, in this process, so its RegisterClassExW fails for real.
	constexpr wchar_t kTakenClass[] = L"Recto.Bootstrap";
	// Another process's window of the same class is on the desktop while this test runs, as when a second test
	// process has launched Recto.exe (D00 T04 section 11): it is not this startup's window and must not count as one.
	const fs::path exe = recto_exe();
	ASSERT_TRUE(fs::exists(exe)) << exe.string() << " is not built";
	Process other;
	ASSERT_NO_FATAL_FAILURE(launch(other, exe, L"", SW_SHOWMINNOACTIVE));
	ASSERT_EQ(WaitForInputIdle(other.info().hProcess, 5000), 0U) << "Recto.exe did not reach its message loop";
	HWND other_window = nullptr;
	for (int attempt = 0; attempt < 50 && other_window == nullptr; ++attempt) {
		for (HWND w = FindWindowExW(nullptr, nullptr, kTakenClass, nullptr); w != nullptr; w = FindWindowExW(nullptr, w, kTakenClass, nullptr)) {
			DWORD owner = 0;
			GetWindowThreadProcessId(w, &owner);
			if (owner == other.info().dwProcessId) {
				other_window = w;
				break;
			}
		}
		if (other_window == nullptr) {
			Sleep(100);
		}
	}
	ASSERT_NE(other_window, nullptr) << "the other Recto.exe showed no " << narrow(kTakenClass) << " window";
	const HINSTANCE instance = GetModuleHandleW(nullptr);
	WNDCLASSEXW taken{};
	taken.cbSize = sizeof(taken);
	taken.lpfnWndProc = DefWindowProcW;
	taken.hInstance = instance;
	taken.lpszClassName = kTakenClass;
	ASSERT_NE(RegisterClassExW(&taken), 0) << "could not take the window class first";

	recto::ui::StartupFailure failure;
	const int code = recto::ui::Application::run(recto::ui::ApplicationOptions{}, SW_SHOWNOACTIVATE, &failure);
	UnregisterClassW(kTakenClass, instance);

	EXPECT_EQ(code, recto::ui::kExitStartupFailed);
	ASSERT_NE(failure.operation, nullptr);
	EXPECT_EQ(std::wstring_view(failure.operation), L"RegisterClassExW");
	EXPECT_EQ(failure.error, static_cast<unsigned long>(ERROR_CLASS_ALREADY_EXISTS));
	// Only this process's windows: a Recto.exe that another test process launched has a window of this class too.
	EXPECT_EQ(find_own_window_of_class(kTakenClass), nullptr) << "a failed startup left a window behind";

	// A null out-parameter is allowed and still fails cleanly.
	ASSERT_NE(RegisterClassExW(&taken), 0);
	EXPECT_EQ(recto::ui::Application::run(recto::ui::ApplicationOptions{}, SW_SHOWNOACTIVATE), recto::ui::kExitStartupFailed);
	UnregisterClassW(kTakenClass, instance);
}

RECTO_UI_TEST(App, DescribesStartupFailure)
{
	using recto::ui::describe_startup_failure;
	const std::wstring known = describe_startup_failure({L"RegisterClassExW", ERROR_CLASS_ALREADY_EXISTS});
	EXPECT_EQ(known.rfind(L"RegisterClassExW failed: ", 0), 0U) << narrow(known);
	EXPECT_NE(known.find(L"(0x00000582)"), std::wstring::npos) << narrow(known);
	EXPECT_EQ(known.find(L'\r'), std::wstring::npos) << "the system text's line break was kept";
	EXPECT_EQ(known.find(L'\n'), std::wstring::npos) << "the system text's line break was kept";
	EXPECT_EQ(known.find(L"Recto"), std::wstring::npos) << "the toolkit text names a product";

	const std::wstring com = describe_startup_failure({L"CoInitializeEx", static_cast<unsigned long>(RPC_E_CHANGED_MODE)});
	EXPECT_EQ(com.rfind(L"CoInitializeEx failed: ", 0), 0U) << narrow(com);
	EXPECT_NE(com.find(L"(0x80010106)"), std::wstring::npos) << narrow(com);

	// A code Windows has no text for still names the step and the code.
	EXPECT_EQ(describe_startup_failure({L"GetMessageW", 0x2FFFFFFFUL}), L"GetMessageW failed (0x2FFFFFFF)");
	EXPECT_EQ(describe_startup_failure({}).rfind(L"Startup failed", 0), 0U);
}

RECTO_UI_TEST(App, SelfTestStartupBudget)
{
	// The host's share of the cold launch target (foundation plan section 8,
	// < 400 ms to an interactive Home window): the median of five warm
	// launch-to-presented-frame-and-exit runs stays under it. The cold,
	// Release, reference-machine measurement with the Home screen belongs to
	// D06 T01 section 7; the 5 s wait in SelfTestExit is only a hang guard.
	constexpr long long kBudgetMs = 400;
	const fs::path exe = recto_exe();
	ASSERT_TRUE(fs::exists(exe)) << exe.string() << " is not built";
	if (!own_desktop_is_displayed()) {
		GTEST_SKIP() << "this process is not on the displayed input desktop (locked or non-interactive session)";
	}
	std::vector<long long> runs;
	for (int run = 0; run < 5; ++run) {
		const auto started = std::chrono::steady_clock::now();
		Process process;
		ASSERT_NO_FATAL_FAILURE(launch(process, exe, L"--self-test-exit"));
		const std::optional<DWORD> code = process.wait(5000);
		ASSERT_TRUE(code.has_value()) << "Recto.exe --self-test-exit was still running after 5 s";
		ASSERT_EQ(*code, static_cast<DWORD>(recto::ui::kExitOk));
		runs.push_back(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count());
	}
	std::sort(runs.begin(), runs.end());
	const long long median = runs[runs.size() / 2];
	::testing::Test::RecordProperty("startup_median_ms", static_cast<int>(median));
	std::printf("Recto.exe --self-test-exit: median of 5 launches %lld ms (min %lld, max %lld)\n", median, runs.front(), runs.back());
	EXPECT_LT(median, kBudgetMs) << "the host's startup exceeds the cold launch budget";
}

RECTO_UI_TEST(App, ClosesWithExitCodeZero)
{
	// Without the flag Recto.exe stays open until its window is closed, then
	// exits 0: the self-test is the only automatic exit.
	const fs::path exe = recto_exe();
	ASSERT_TRUE(fs::exists(exe)) << exe.string() << " is not built";
	Process process;
	ASSERT_NO_FATAL_FAILURE(launch(process, exe, L""));
	ASSERT_EQ(WaitForInputIdle(process.info().hProcess, 5000), 0U) << "Recto.exe did not reach its message loop";
	WindowSearch search{process.info().dwProcessId, nullptr};
	for (int attempt = 0; attempt < 50 && search.found == nullptr; ++attempt) {
		EnumWindows(find_visible_window, reinterpret_cast<LPARAM>(&search));
		if (search.found == nullptr) {
			Sleep(100);
		}
	}
	ASSERT_NE(search.found, nullptr) << "Recto.exe showed no window";
	EXPECT_FALSE(process.wait(500).has_value()) << "Recto.exe exited without being asked";
	PostMessageW(search.found, WM_CLOSE, 0, 0);
	const std::optional<DWORD> code = process.wait(5000);
	ASSERT_TRUE(code.has_value()) << "Recto.exe did not exit after WM_CLOSE";
	EXPECT_EQ(*code, static_cast<DWORD>(recto::ui::kExitOk));
}
