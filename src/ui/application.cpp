// Application::run: the Win32 message loop and the first window.
//
// The window is a bootstrap until ui::Window lands (D10 T01 section 4, custom
// frame, Mica Alt, dark mode, minimum size) and the loop drains through the
// ui::Dispatcher wait once it exists (D10 T01 section 3). What this file owns
// and keeps: one loop per process on the calling thread, the exit code, and
// the --self-test-exit verdict.
#include "pch.h"

#include <recto/ui/application.h>

#include <dwmapi.h>

// The library names the system import it needs, so every consumer that calls
// Application::run links without repeating it.
#pragma comment(lib, "dwmapi.lib")

namespace recto::ui {

namespace {

constexpr wchar_t kWindowClass[] = L"Recto.Bootstrap";
constexpr wchar_t kWindowTitle[] = L"Recto";

struct WindowState {
	bool self_test_exit{false};
	bool first_frame_done{false};
	int exit_code{kExitOk};
};

// True when `desktop` is the desktop that receives user input, on a window
// station the person at the desk can see. A window on any other desktop (one
// made with CreateDesktopW and never switched to, or the default desktop while
// the secure desktop is up) is never displayed, however visible its style.
bool desktop_is_displayed(HDESK desktop) noexcept
{
	BOOL receives_input = FALSE;
	DWORD needed = 0;
	if (desktop == nullptr || GetUserObjectInformationW(desktop, UOI_IO, &receives_input, sizeof(receives_input), &needed) == FALSE ||
		receives_input == FALSE) {
		return false;
	}
	USEROBJECTFLAGS flags{};
	const HWINSTA station = GetProcessWindowStation();
	return station != nullptr && GetUserObjectInformationW(station, UOI_FLAGS, &flags, sizeof(flags), &needed) != FALSE &&
		(flags.dwFlags & WSF_VISIBLE) != 0;
}

// What the running process proves about itself. The manifest XML on disk can
// be right while the linker never embedded it, and a painted frame can still
// fail to reach the screen, so the process checks itself.
SelfTestFacts observe_self_test(HWND window) noexcept
{
	SelfTestFacts facts;
	facts.window_visible = IsWindowVisible(window) != FALSE;
	// The window's style says nothing about where it is shown: it must sit on
	// the input desktop and must not be cloaked by the compositor.
	facts.on_input_desktop = desktop_is_displayed(GetThreadDesktop(GetCurrentThreadId()));
	DWORD cloaked = 1;
	facts.not_cloaked = SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked == 0;
	// DwmFlush blocks until the compositor's next present. The bootstrap paints
	// through GDI into the window's redirection surface, which that present
	// composes, so a successful flush after EndPaint is the first present that
	// can carry the frame. It proves nothing on its own: the checks above say
	// whether that present reaches a displayed desktop.
	// Occlusion is deliberately not checked: a window another app covers is
	// still composed into the displayed desktop's scene, so its frame was
	// presented. Requiring the top of the z-order would fail ordinary launches
	// under a topmost window and could only be met by stealing the foreground.
	facts.flush_result = DwmFlush();
	facts.per_monitor_v2 =
		AreDpiAwarenessContextsEqual(GetWindowDpiAwarenessContext(window), DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE;
	facts.code_page = GetACP();
	return facts;
}

LRESULT CALLBACK bootstrap_window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
	if (message == WM_NCCREATE) {
		const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lparam);
		SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
	}
	auto* state = reinterpret_cast<WindowState*>(GetWindowLongPtrW(window, GWLP_USERDATA));
	switch (message) {
	case WM_PAINT: {
		PAINTSTRUCT paint{};
		const HDC dc = BeginPaint(window, &paint);
		// A system colour, not a hex value: the bootstrap has no tokens yet (D10 T01 section 8).
		FillRect(dc, &paint.rcPaint, GetSysColorBrush(COLOR_WINDOW));
		EndPaint(window, &paint);
		if (state != nullptr && state->self_test_exit && !state->first_frame_done) {
			state->first_frame_done = true;
			state->exit_code = self_test_verdict(observe_self_test(window));
			PostMessageW(window, WM_CLOSE, 0, 0);
		}
		return 0;
	}
	case WM_DESTROY:
		PostQuitMessage(state != nullptr ? state->exit_code : kExitOk);
		return 0;
	default:
		return DefWindowProcW(window, message, wparam, lparam);
	}
}

void report(StartupFailure* failure, const wchar_t* operation, unsigned long error) noexcept
{
	if (failure != nullptr) {
		failure->operation = operation;
		failure->error = error;
	}
}

} // namespace

int self_test_verdict(const SelfTestFacts& facts) noexcept
{
	if (!facts.window_visible || !facts.on_input_desktop || !facts.not_cloaked || FAILED(facts.flush_result)) {
		return kExitSelfTestPresentation;
	}
	if (!facts.per_monitor_v2) {
		return kExitSelfTestDpiAwareness;
	}
	if (facts.code_page != CP_UTF8) {
		return kExitSelfTestCodePage;
	}
	return kExitOk;
}

std::wstring describe_startup_failure(const StartupFailure& failure)
{
	const wchar_t* operation = failure.operation != nullptr ? failure.operation : L"Startup";
	wchar_t code[16]{};
	if (swprintf_s(code, L"0x%08lX", failure.error) < 0) {
		code[0] = L'\0';
	}

	wchar_t* system_text = nullptr;
	const DWORD length = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
		nullptr, failure.error, 0, reinterpret_cast<wchar_t*>(&system_text), 0, nullptr);
	std::wstring message(operation);
	message += L" failed";
	if (length > 0 && system_text != nullptr) {
		std::wstring text(system_text, length);
		while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n' || text.back() == L' ' || text.back() == L'.')) {
			text.pop_back();
		}
		if (!text.empty()) {
			message += L": ";
			message += text;
		}
	}
	if (system_text != nullptr) {
		LocalFree(system_text);
	}
	message += L" (";
	message += code;
	message += L")";
	return message;
}

int Application::run(const ApplicationOptions& options, int show_command, StartupFailure* failure)
{
	const HINSTANCE instance = GetModuleHandleW(nullptr);
	WNDCLASSEXW window_class{};
	window_class.cbSize = sizeof(window_class);
	window_class.style = CS_HREDRAW | CS_VREDRAW;
	window_class.lpfnWndProc = bootstrap_window_proc;
	window_class.hInstance = instance;
	window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	window_class.lpszClassName = kWindowClass;
	if (RegisterClassExW(&window_class) == 0) {
		report(failure, L"RegisterClassExW", GetLastError());
		return kExitStartupFailed;
	}

	// Mouse input arrives as WM_POINTER messages like touch and pen, so the
	// toolkit has one input path (D10 T01 section 12). Failure is not fatal:
	// the window still receives mouse messages.
	(void)EnableMouseInPointer(TRUE);

	WindowState state;
	state.self_test_exit = options.self_test_exit;
	const HWND window = CreateWindowExW(0, kWindowClass, kWindowTitle, WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
		CW_USEDEFAULT, CW_USEDEFAULT, nullptr, nullptr, instance, &state);
	if (window == nullptr) {
		report(failure, L"CreateWindowExW", GetLastError());
		UnregisterClassW(kWindowClass, instance);
		return kExitStartupFailed;
	}
	ShowWindow(window, options.self_test_exit ? SW_SHOWNOACTIVATE : show_command);
	UpdateWindow(window);

	MSG message{};
	int exit_code = kExitOk;
	for (;;) {
		const BOOL got = GetMessageW(&message, nullptr, 0, 0);
		if (got == 0) {
			exit_code = static_cast<int>(message.wParam);
			break;
		}
		if (got == -1) {
			report(failure, L"GetMessageW", GetLastError());
			// The loop cannot continue; take the window down so the process exits.
			DestroyWindow(window);
			exit_code = kExitStartupFailed;
			break;
		}
		TranslateMessage(&message);
		DispatchMessageW(&message);
	}
	UnregisterClassW(kWindowClass, instance);
	return exit_code;
}

} // namespace recto::ui
