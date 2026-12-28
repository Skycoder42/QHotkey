#include "qhotkey.h"
#include "qhotkey_p.h"

// X11 and Wayland are served by the same binary, the backend is picked at runtime

#if defined(QHOTKEY_HAVE_X11) && defined(QHOTKEY_HAVE_WAYLAND)

static bool useWayland()
{
	// cached, hotkeys may outlive the application object
	static const bool wayland = QHotkeyBackend::waylandPlatformActive();
	return wayland;
}

QHotkeyPrivate *QHotkeyPrivate::instance()
{
	return useWayland() ? QHotkeyBackend::waylandInstance() : QHotkeyBackend::x11Instance();
}

bool QHotkeyPrivate::isPlatformSupported()
{
	return useWayland() ? QHotkeyBackend::waylandPlatformSupported() : QHotkeyBackend::x11PlatformSupported();
}

#elif defined(QHOTKEY_HAVE_WAYLAND)

QHotkeyPrivate *QHotkeyPrivate::instance()
{
	return QHotkeyBackend::waylandInstance();
}

bool QHotkeyPrivate::isPlatformSupported()
{
	return QHotkeyBackend::waylandPlatformSupported();
}

#elif defined(QHOTKEY_HAVE_X11)

QHotkeyPrivate *QHotkeyPrivate::instance()
{
	return QHotkeyBackend::x11Instance();
}

bool QHotkeyPrivate::isPlatformSupported()
{
	return QHotkeyBackend::x11PlatformSupported();
}

#else
	#error "QHotkey needs at least one of the X11 and Wayland backends"
#endif
