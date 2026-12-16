/*
 * OSARA: Open Source Accessibility for the REAPER Application
 * Linux accessibility wrapper header
 * License: GNU General Public License version 2.0
 */

#ifndef linuxa11y_wrapper_h
#define linuxa11y_wrapper_h

#include <string>

// Forward declaration — we include this header in TUs that haven't pulled in
// the Win32/SWELL types yet.
struct HWND__;
typedef struct HWND__ *HWND;

namespace LinuxA11yWrapper {
	void init();
	void announce(const std::string& message, bool interrupt);
	void destroy();

	// Install a timer-based focus tracker on the given top-level window so
	// that newly-focused controls (in dialogs, FX windows, etc.) get
	// announced. SWELL on Linux uses GdkWindow-only custom-drawn widgets,
	// which AT-SPI cannot see, so OSARA has to read them itself. Mirrors the
	// EVENT_OBJECT_FOCUS half of the Windows handleWinEvent path.
	void startFocusHook(HWND mainHwnd);
	void stopFocusHook();

	// Register a callback to run when the focus or the focused item inside a
	// list changes. childId is 0 for the control itself and item index + 1
	// for a list view's focused item, as MSAA reports it.
	void setFocusCallback(void (*callback)(HWND focus, long childId));

	// translateAccel handler for VK_RETURN. SWELL's dialog wndproc maps Enter
	// onto the dialog's default button; Win32's dialog manager activates the
	// *focused* button when there is one. We synthesize WM_COMMAND/BN_CLICKED
	// for the focused push button and consume the key so SWELL doesn't then
	// fire the default button too. The argument is a SWELL MSG*, taken as
	// void* so this header doesn't have to drag in swell-types.h. Returns -1
	// if the key was consumed (caller should stop further handling), 0
	// otherwise.
	int handleEnterKey(void* msg);


	// The accessible value of a control whose window text says nothing, such
	// as a slider standing for a parameter: text is what screen readers
	// should read as its value. When the control has focus and report is
	// true, the change is reported as a value change, which screen readers
	// speak; the text is also used whenever the control gets focus later.
	void setValueText(HWND control, const std::string& text, bool report);

	// The accessible description of a control, such as a Preferences control's
	// help text. It is applied on the next sync, and reported immediately when
	// the control has focus.
	void setDescription(HWND control, const std::string& text);
}

#endif
