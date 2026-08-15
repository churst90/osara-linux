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

	// translateAccel handler for VK_RETURN. SWELL's dialog wndproc maps Enter
	// onto the dialog's default button; Win32's dialog manager activates the
	// *focused* button when there is one. We synthesize WM_COMMAND/BN_CLICKED
	// for the focused push button and consume the key so SWELL doesn't then
	// fire the default button too. The argument is a SWELL MSG*, taken as
	// void* so this header doesn't have to drag in swell-types.h. Returns -1
	// if the key was consumed (caller should stop further handling), 0
	// otherwise.
	int handleEnterKey(void* msg);

	// translateAccel observer for SWELL menu popups. When the user presses
	// VK_UP/VK_DOWN/VK_HOME/VK_END inside a __SWELL_MENU popup, mirror
	// SWELL's private sel_vis walk and announce the newly highlighted item.
	// Always returns 0 — we just listen, SWELL still does the actual nav.
	int handleMenuNav(void* msg);
}

#endif
