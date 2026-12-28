#include "qhotkey.h"
#include "qhotkey_p.h"

#include <QGuiApplication>
#include <QSet>
#include <QThread>
#include <QVector>

#include <cstring>

#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "xx-hotkey-v1-client-protocol.h"
#include "xdg-activation-v1-client-protocol.h"

#if !QT_CONFIG(wayland)
	#error "The Wayland backend of QHotkey requires a Qt build with Wayland support"
#endif

class QHotkeyPrivateWayland : public QHotkeyPrivate
{
public:
	QHotkeyPrivateWayland();
	~QHotkeyPrivateWayland() override;

	// QAbstractNativeEventFilter interface
	bool nativeEventFilter(const QByteArray &eventType, void *message, _NATIVE_EVENT_RESULT *result) override;

	bool isSupported();
	void disconnectFromCompositor();

protected:
	// QHotkeyPrivate interface
	quint32 nativeKeycode(Qt::Key keycode, bool &ok) override;
	quint32 nativeModifiers(Qt::KeyboardModifiers modifiers, bool &ok) override;
	bool registerShortcut(QHotkey::NativeShortcut shortcut) override;
	bool unregisterShortcut(QHotkey::NativeShortcut shortcut) override;

private:
	enum class Reply {
		Pending,
		Bound,
		Denied
	};
	enum class Event {
		Activated,
		Released
	};

	struct Binding {
		QHotkeyPrivateWayland *self;
		QHotkey::NativeShortcut shortcut;
		xx_hotkey_v1 *hotkey;
		Reply reply;
		QString message;
		bool registering;
		bool tokenPending;
		QVector<Event> deferred; // events received while the token was pending
	};

	struct TokenRequest {
		Binding *binding;
		xdg_activation_token_v1 *token;
	};

	static const quint32 validModifiers;
	static const wl_registry_listener registryListener;
	static const xx_hotkey_v1_listener hotkeyListener;
	static const xdg_activation_token_v1_listener tokenListener;

	wl_display *display = nullptr;
	wl_registry *registry = nullptr;
	xx_hotkey_manager_v1 *manager = nullptr;
	quint32 managerName = 0;
	bool managerUsed = false;
	xdg_activation_v1 *activation = nullptr;
	quint32 activationName = 0;
	QHash<QHotkey::NativeShortcut, Binding*> bindings;
	QSet<TokenRequest*> tokenRequests;

	bool connectToCompositor();
	void destroyBinding(Binding *binding);
	void withdrawBinding(Binding *binding, const QString &message);
	bool requestActivationToken(Binding *binding, quint32 serial);
	void activateWithToken(QHotkey::NativeShortcut shortcut, const QByteArray &token);

	static QByteArray appId();
	static QString describe(QHotkey::NativeShortcut shortcut);

	static void handleGlobal(void *data, wl_registry *registry, uint32_t name, const char *interface, uint32_t version);
	static void handleGlobalRemove(void *data, wl_registry *registry, uint32_t name);
	static void handleBound(void *data, xx_hotkey_v1 *hotkey);
	static void handleDenied(void *data, xx_hotkey_v1 *hotkey, uint32_t reason, const char *message);
	static void handleRevoked(void *data, xx_hotkey_v1 *hotkey, const char *message);
	static void handleTriggered(void *data, xx_hotkey_v1 *hotkey, uint32_t serial, uint32_t time);
	static void handleReleased(void *data, xx_hotkey_v1 *hotkey, uint32_t serial, uint32_t time);
	static void handleTokenDone(void *data, xdg_activation_token_v1 *token, const char *tokenString);
};
Q_GLOBAL_STATIC(QHotkeyPrivateWayland, hotkeyPrivateWayland)

static QNativeInterface::QWaylandApplication *waylandApplication()
{
	auto *app = qobject_cast<QGuiApplication*>(QCoreApplication::instance());
	return app ? app->nativeInterface<QNativeInterface::QWaylandApplication>() : nullptr;
}

// the Wayland connection is closed before the global static gets destroyed
static void disconnectAtExit()
{
	if(hotkeyPrivateWayland.exists() && !hotkeyPrivateWayland.isDestroyed())
		hotkeyPrivateWayland->disconnectFromCompositor();
}

QHotkeyPrivate *QHotkeyBackend::waylandInstance()
{
	return hotkeyPrivateWayland;
}

bool QHotkeyBackend::waylandPlatformActive()
{
	return waylandApplication() != nullptr;
}

bool QHotkeyBackend::waylandPlatformSupported()
{
	if(!waylandApplication())
		return false;
	return hotkeyPrivateWayland->isSupported();
}

const quint32 QHotkeyPrivateWayland::validModifiers = XX_HOTKEY_MANAGER_V1_MODIFIERS_SHIFT |
													  XX_HOTKEY_MANAGER_V1_MODIFIERS_CTRL |
													  XX_HOTKEY_MANAGER_V1_MODIFIERS_ALT |
													  XX_HOTKEY_MANAGER_V1_MODIFIERS_SUPER;

const wl_registry_listener QHotkeyPrivateWayland::registryListener = {
	QHotkeyPrivateWayland::handleGlobal,
	QHotkeyPrivateWayland::handleGlobalRemove
};

const xx_hotkey_v1_listener QHotkeyPrivateWayland::hotkeyListener = {
	QHotkeyPrivateWayland::handleBound,
	QHotkeyPrivateWayland::handleDenied,
	QHotkeyPrivateWayland::handleRevoked,
	QHotkeyPrivateWayland::handleTriggered,
	QHotkeyPrivateWayland::handleReleased
};

const xdg_activation_token_v1_listener QHotkeyPrivateWayland::tokenListener = {
	QHotkeyPrivateWayland::handleTokenDone
};

QHotkeyPrivateWayland::QHotkeyPrivateWayland()
{
	if(thread() != qApp->thread())
		moveToThread(qApp->thread());
}

QHotkeyPrivateWayland::~QHotkeyPrivateWayland()
{
	qRemovePostRoutine(disconnectAtExit);
	if(waylandApplication())
		disconnectFromCompositor();
}

bool QHotkeyPrivateWayland::nativeEventFilter(const QByteArray &eventType, void *message, _NATIVE_EVENT_RESULT *result)
{
	Q_UNUSED(eventType)
	Q_UNUSED(message)
	Q_UNUSED(result)
	return false;
}

bool QHotkeyPrivateWayland::isSupported()
{
	auto check = [this]() -> bool {
		return connectToCompositor() && manager;
	};

	if(QThread::currentThread() == thread())
		return check();
	bool supported = false;
	QMetaObject::invokeMethod(this, check, Qt::BlockingQueuedConnection, &supported);
	return supported;
}

bool QHotkeyPrivateWayland::connectToCompositor()
{
	if(display)
		return true;

	auto *waylandApp = waylandApplication();
	if(!waylandApp || !waylandApp->display())
		return false;

	display = waylandApp->display();
	registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &registryListener, this);
	wl_display_roundtrip(display);
	qAddPostRoutine(disconnectAtExit);
	return true;
}

void QHotkeyPrivateWayland::disconnectFromCompositor()
{
	if(!display)
		return;

	const QList<Binding*> allBindings = bindings.values();
	for(Binding *binding : allBindings)
		destroyBinding(binding);
	if(manager)
		xx_hotkey_manager_v1_destroy(manager);
	if(activation)
		xdg_activation_v1_destroy(activation);
	wl_registry_destroy(registry);
	wl_display_flush(display);

	manager = nullptr;
	activation = nullptr;
	registry = nullptr;
	display = nullptr;
}

static const struct {
	Qt::Key key;
	xkb_keysym_t keysym;
} keyTable[] = {
	{Qt::Key_Escape, XKB_KEY_Escape},
	{Qt::Key_Tab, XKB_KEY_Tab},
	{Qt::Key_Backtab, XKB_KEY_Tab},
	{Qt::Key_Backspace, XKB_KEY_BackSpace},
	{Qt::Key_Return, XKB_KEY_Return},
	{Qt::Key_Enter, XKB_KEY_KP_Enter},
	{Qt::Key_Insert, XKB_KEY_Insert},
	{Qt::Key_Delete, XKB_KEY_Delete},
	{Qt::Key_Pause, XKB_KEY_Pause},
	{Qt::Key_Print, XKB_KEY_Print},
	{Qt::Key_SysReq, XKB_KEY_Sys_Req},
	{Qt::Key_Clear, XKB_KEY_Clear},
	{Qt::Key_Home, XKB_KEY_Home},
	{Qt::Key_End, XKB_KEY_End},
	{Qt::Key_Left, XKB_KEY_Left},
	{Qt::Key_Up, XKB_KEY_Up},
	{Qt::Key_Right, XKB_KEY_Right},
	{Qt::Key_Down, XKB_KEY_Down},
	{Qt::Key_PageUp, XKB_KEY_Page_Up},
	{Qt::Key_PageDown, XKB_KEY_Page_Down},
	{Qt::Key_Menu, XKB_KEY_Menu},
	{Qt::Key_Help, XKB_KEY_Help},

	{Qt::Key_Shift, XKB_KEY_Shift_L},
	{Qt::Key_Control, XKB_KEY_Control_L},
	{Qt::Key_Meta, XKB_KEY_Super_L},
	{Qt::Key_Alt, XKB_KEY_Alt_L},
	{Qt::Key_AltGr, XKB_KEY_ISO_Level3_Shift},
	{Qt::Key_Super_L, XKB_KEY_Super_L},
	{Qt::Key_Super_R, XKB_KEY_Super_R},
	{Qt::Key_Hyper_L, XKB_KEY_Hyper_L},
	{Qt::Key_Hyper_R, XKB_KEY_Hyper_R},
	{Qt::Key_CapsLock, XKB_KEY_Caps_Lock},
	{Qt::Key_NumLock, XKB_KEY_Num_Lock},
	{Qt::Key_ScrollLock, XKB_KEY_Scroll_Lock},

	{Qt::Key_VolumeDown, XKB_KEY_XF86AudioLowerVolume},
	{Qt::Key_VolumeMute, XKB_KEY_XF86AudioMute},
	{Qt::Key_VolumeUp, XKB_KEY_XF86AudioRaiseVolume},
	{Qt::Key_MicMute, XKB_KEY_XF86AudioMicMute},
	{Qt::Key_MediaPlay, XKB_KEY_XF86AudioPlay},
	{Qt::Key_MediaTogglePlayPause, XKB_KEY_XF86AudioPlay},
	{Qt::Key_MediaPause, XKB_KEY_XF86AudioPause},
	{Qt::Key_MediaStop, XKB_KEY_XF86AudioStop},
	{Qt::Key_MediaPrevious, XKB_KEY_XF86AudioPrev},
	{Qt::Key_MediaLast, XKB_KEY_XF86AudioPrev},
	{Qt::Key_MediaNext, XKB_KEY_XF86AudioNext},
	{Qt::Key_MediaRecord, XKB_KEY_XF86AudioRecord},
	{Qt::Key_AudioRewind, XKB_KEY_XF86AudioRewind},
	{Qt::Key_AudioForward, XKB_KEY_XF86AudioForward},
	{Qt::Key_Eject, XKB_KEY_XF86Eject},

	{Qt::Key_Back, XKB_KEY_XF86Back},
	{Qt::Key_Forward, XKB_KEY_XF86Forward},
	{Qt::Key_Stop, XKB_KEY_XF86Stop},
	{Qt::Key_Refresh, XKB_KEY_XF86Refresh},
	{Qt::Key_HomePage, XKB_KEY_XF86HomePage},
	{Qt::Key_Favorites, XKB_KEY_XF86Favorites},
	{Qt::Key_Search, XKB_KEY_XF86Search},
	{Qt::Key_OpenUrl, XKB_KEY_XF86OpenURL},
	{Qt::Key_WWW, XKB_KEY_XF86WWW},
	{Qt::Key_LaunchMail, XKB_KEY_XF86Mail},
	{Qt::Key_LaunchMedia, XKB_KEY_XF86AudioMedia},
	{Qt::Key_Calculator, XKB_KEY_XF86Calculator},
	{Qt::Key_Explorer, XKB_KEY_XF86Explorer},
	{Qt::Key_Tools, XKB_KEY_XF86Tools},
	{Qt::Key_Launch0, XKB_KEY_XF86MyComputer},
	{Qt::Key_Launch1, XKB_KEY_XF86Calculator},
	{Qt::Key_Launch2, XKB_KEY_XF86Launch0},
	{Qt::Key_Launch3, XKB_KEY_XF86Launch1},
	{Qt::Key_Launch4, XKB_KEY_XF86Launch2},
	{Qt::Key_Launch5, XKB_KEY_XF86Launch3},
	{Qt::Key_Launch6, XKB_KEY_XF86Launch4},
	{Qt::Key_Launch7, XKB_KEY_XF86Launch5},
	{Qt::Key_Launch8, XKB_KEY_XF86Launch6},
	{Qt::Key_Launch9, XKB_KEY_XF86Launch7},
	{Qt::Key_LaunchA, XKB_KEY_XF86Launch8},
	{Qt::Key_LaunchB, XKB_KEY_XF86Launch9},
	{Qt::Key_LaunchC, XKB_KEY_XF86LaunchA},
	{Qt::Key_LaunchD, XKB_KEY_XF86LaunchB},
	{Qt::Key_LaunchE, XKB_KEY_XF86LaunchC},
	{Qt::Key_LaunchF, XKB_KEY_XF86LaunchD},

	{Qt::Key_PowerOff, XKB_KEY_XF86PowerOff},
	{Qt::Key_Sleep, XKB_KEY_XF86Sleep},
	{Qt::Key_Standby, XKB_KEY_XF86Standby},
	{Qt::Key_WakeUp, XKB_KEY_XF86WakeUp},
	{Qt::Key_ScreenSaver, XKB_KEY_XF86ScreenSaver},
	{Qt::Key_MonBrightnessUp, XKB_KEY_XF86MonBrightnessUp},
	{Qt::Key_MonBrightnessDown, XKB_KEY_XF86MonBrightnessDown},
	{Qt::Key_KeyboardLightOnOff, XKB_KEY_XF86KbdLightOnOff},
	{Qt::Key_KeyboardBrightnessUp, XKB_KEY_XF86KbdBrightnessUp},
	{Qt::Key_KeyboardBrightnessDown, XKB_KEY_XF86KbdBrightnessDown}
};

quint32 QHotkeyPrivateWayland::nativeKeycode(Qt::Key keycode, bool &ok)
{
	for(const auto &entry : keyTable) {
		if(entry.key == keycode) {
			ok = true;
			return entry.keysym;
		}
	}

	if(keycode >= Qt::Key_F1 && keycode <= Qt::Key_F35) {
		ok = true;
		return XKB_KEY_F1 + (keycode - Qt::Key_F1);
	}

	// unicode keys, the protocol expects the unshifted keysym
	if(keycode >= Qt::Key_Space && keycode < Qt::Key_Escape) {
		const xkb_keysym_t keysym = xkb_keysym_to_lower(xkb_utf32_to_keysym(static_cast<uint32_t>(keycode)));
		ok = (keysym != XKB_KEY_NoSymbol);
		return keysym;
	}

	return 0;
}

quint32 QHotkeyPrivateWayland::nativeModifiers(Qt::KeyboardModifiers modifiers, bool &ok)
{
	quint32 nMods = 0;
	if (modifiers & Qt::ShiftModifier)
		nMods |= XX_HOTKEY_MANAGER_V1_MODIFIERS_SHIFT;
	if (modifiers & Qt::ControlModifier)
		nMods |= XX_HOTKEY_MANAGER_V1_MODIFIERS_CTRL;
	if (modifiers & Qt::AltModifier)
		nMods |= XX_HOTKEY_MANAGER_V1_MODIFIERS_ALT;
	if (modifiers & Qt::MetaModifier)
		nMods |= XX_HOTKEY_MANAGER_V1_MODIFIERS_SUPER;
	ok = true;
	return nMods;
}

bool QHotkeyPrivateWayland::registerShortcut(QHotkey::NativeShortcut shortcut)
{
	if(!connectToCompositor() || !manager) {
		error = QStringLiteral("The Wayland compositor does not offer the xx-hotkey-v1 protocol");
		return false;
	}
	// would be a fatal protocol error
	if(shortcut.key == XKB_KEY_NoSymbol || (shortcut.modifier & ~validModifiers)) {
		error = QStringLiteral("Invalid keysym or modifiers");
		return false;
	}
	if(bindings.contains(shortcut))
		return true;

	if(!managerUsed) {
		const QByteArray id = appId();
		if(!id.isEmpty())
			xx_hotkey_manager_v1_set_app_id(manager, id.constData());
		managerUsed = true;
	}

	auto *binding = new Binding{this, shortcut, xx_hotkey_manager_v1_create_hotkey(manager),
								Reply::Pending, QString(), true, false, {}};
	bindings.insert(shortcut, binding);
	xx_hotkey_v1_add_listener(binding->hotkey, &hotkeyListener, binding);
	xx_hotkey_v1_set_key_trigger(binding->hotkey, shortcut.key, shortcut.modifier);
	xx_hotkey_v1_commit(binding->hotkey);

	// a reply that arrives after the roundtrip is handled like a revocation
	const bool connectionLost = wl_display_roundtrip(display) < 0;
	binding->registering = false;

	if(connectionLost || binding->reply == Reply::Denied) {
		error = connectionLost ? QStringLiteral("Lost the connection to the Wayland compositor") : binding->message;
		destroyBinding(binding);
		return false;
	}
	return true;
}

bool QHotkeyPrivateWayland::unregisterShortcut(QHotkey::NativeShortcut shortcut)
{
	if(Binding *binding = bindings.value(shortcut)) {
		destroyBinding(binding);
		wl_display_flush(display);
	}
	return true;
}

void QHotkeyPrivateWayland::destroyBinding(Binding *binding)
{
	const QList<TokenRequest*> requests = tokenRequests.values();
	for(TokenRequest *request : requests) {
		if(request->binding == binding) {
			tokenRequests.remove(request);
			xdg_activation_token_v1_destroy(request->token);
			delete request;
		}
	}

	bindings.remove(binding->shortcut);
	xx_hotkey_v1_destroy(binding->hotkey);
	delete binding;
}

void QHotkeyPrivateWayland::withdrawBinding(Binding *binding, const QString &message)
{
	const QHotkey::NativeShortcut shortcut = binding->shortcut;
	qCWarning(logQHotkey).noquote() << "The Wayland compositor withdrew the hotkey" << describe(shortcut)
									<< (message.isEmpty() ? QString() : QStringLiteral("(%1)").arg(message));
	destroyBinding(binding);
	revokeShortcut(shortcut);
}

// Qt does not know the serial of the hotkey, so it could not activate a window in response to it
bool QHotkeyPrivateWayland::requestActivationToken(Binding *binding, quint32 serial)
{
	auto *waylandApp = waylandApplication();
	wl_seat *seat = waylandApp ? waylandApp->seat() : nullptr;
	if(!activation || !seat)
		return false;

	auto *request = new TokenRequest{binding, xdg_activation_v1_get_activation_token(activation)};
	tokenRequests.insert(request);
	xdg_activation_token_v1_add_listener(request->token, &tokenListener, request);
	xdg_activation_token_v1_set_serial(request->token, serial, seat);
	const QByteArray id = appId();
	if(!id.isEmpty())
		xdg_activation_token_v1_set_app_id(request->token, id.constData());
	xdg_activation_token_v1_commit(request->token);
	wl_display_flush(display);
	return true;
}

void QHotkeyPrivateWayland::activateWithToken(QHotkey::NativeShortcut shortcut, const QByteArray &token)
{
	// picked up by Qt the next time a window is shown or activated
	qputenv("XDG_ACTIVATION_TOKEN", token);
	activateShortcut(shortcut);
	// runs after the queued activated signals, a stale token would shadow the ones Qt requests itself
	QMetaObject::invokeMethod(this, [token]() {
		if(qgetenv("XDG_ACTIVATION_TOKEN") == token)
			qunsetenv("XDG_ACTIVATION_TOKEN");
	}, Qt::QueuedConnection);
}

QByteArray QHotkeyPrivateWayland::appId()
{
	QByteArray id = QGuiApplication::desktopFileName().toUtf8();
	if(id.endsWith(".desktop"))
		id.chop(8);
	return id;
}

QString QHotkeyPrivateWayland::describe(QHotkey::NativeShortcut shortcut)
{
	QString description;
	if(shortcut.modifier & XX_HOTKEY_MANAGER_V1_MODIFIERS_CTRL)
		description += QStringLiteral("Ctrl+");
	if(shortcut.modifier & XX_HOTKEY_MANAGER_V1_MODIFIERS_ALT)
		description += QStringLiteral("Alt+");
	if(shortcut.modifier & XX_HOTKEY_MANAGER_V1_MODIFIERS_SHIFT)
		description += QStringLiteral("Shift+");
	if(shortcut.modifier & XX_HOTKEY_MANAGER_V1_MODIFIERS_SUPER)
		description += QStringLiteral("Super+");

	char name[64];
	if(xkb_keysym_get_name(shortcut.key, name, sizeof(name)) > 0)
		description += QString::fromUtf8(name);
	else
		description += QStringLiteral("0x%1").arg(shortcut.key, 0, 16);
	return description;
}

void QHotkeyPrivateWayland::handleGlobal(void *data, wl_registry *registry, uint32_t name, const char *interface, uint32_t version)
{
	Q_UNUSED(version)
	auto *self = static_cast<QHotkeyPrivateWayland*>(data);

	if(!self->manager && strcmp(interface, xx_hotkey_manager_v1_interface.name) == 0) {
		self->manager = static_cast<xx_hotkey_manager_v1*>(wl_registry_bind(registry, name, &xx_hotkey_manager_v1_interface, 1));
		self->managerName = name;
		self->managerUsed = false;
	} else if(!self->activation && strcmp(interface, xdg_activation_v1_interface.name) == 0) {
		self->activation = static_cast<xdg_activation_v1*>(wl_registry_bind(registry, name, &xdg_activation_v1_interface, 1));
		self->activationName = name;
	}
}

void QHotkeyPrivateWayland::handleGlobalRemove(void *data, wl_registry *registry, uint32_t name)
{
	Q_UNUSED(registry)
	auto *self = static_cast<QHotkeyPrivateWayland*>(data);

	if(self->manager && name == self->managerName) {
		xx_hotkey_manager_v1_destroy(self->manager);
		self->manager = nullptr;
	} else if(self->activation && name == self->activationName) {
		xdg_activation_v1_destroy(self->activation);
		self->activation = nullptr;
	}
}

void QHotkeyPrivateWayland::handleBound(void *data, xx_hotkey_v1 *hotkey)
{
	Q_UNUSED(hotkey)
	static_cast<Binding*>(data)->reply = Reply::Bound;
}

void QHotkeyPrivateWayland::handleDenied(void *data, xx_hotkey_v1 *hotkey, uint32_t reason, const char *message)
{
	Q_UNUSED(hotkey)
	auto *binding = static_cast<Binding*>(data);

	binding->reply = Reply::Denied;
	binding->message = QString::fromUtf8(message);
	if(binding->message.isEmpty()) {
		binding->message = (reason == XX_HOTKEY_V1_DENY_REASON_ALREADY_BOUND) ?
							   QStringLiteral("The shortcut is already bound by another application") :
							   QStringLiteral("The shortcut is not permitted by the compositor");
	}

	if(!binding->registering)
		binding->self->withdrawBinding(binding, binding->message);
}

void QHotkeyPrivateWayland::handleRevoked(void *data, xx_hotkey_v1 *hotkey, const char *message)
{
	Q_UNUSED(hotkey)
	auto *binding = static_cast<Binding*>(data);

	binding->reply = Reply::Denied;
	binding->message = QString::fromUtf8(message);
	if(!binding->registering)
		binding->self->withdrawBinding(binding, binding->message);
}

void QHotkeyPrivateWayland::handleTriggered(void *data, xx_hotkey_v1 *hotkey, uint32_t serial, uint32_t time)
{
	Q_UNUSED(hotkey)
	Q_UNUSED(time)
	auto *binding = static_cast<Binding*>(data);

	if(binding->tokenPending)
		binding->deferred.append(Event::Activated);
	else if(binding->self->requestActivationToken(binding, serial))
		binding->tokenPending = true;
	else
		binding->self->activateShortcut(binding->shortcut);
}

void QHotkeyPrivateWayland::handleReleased(void *data, xx_hotkey_v1 *hotkey, uint32_t serial, uint32_t time)
{
	Q_UNUSED(hotkey)
	Q_UNUSED(serial)
	Q_UNUSED(time)
	auto *binding = static_cast<Binding*>(data);

	if(binding->tokenPending)
		binding->deferred.append(Event::Released);
	else
		binding->self->releaseShortcut(binding->shortcut);
}

void QHotkeyPrivateWayland::handleTokenDone(void *data, xdg_activation_token_v1 *token, const char *tokenString)
{
	auto *request = static_cast<TokenRequest*>(data);
	Binding *binding = request->binding;
	QHotkeyPrivateWayland *self = binding->self;

	self->tokenRequests.remove(request);
	xdg_activation_token_v1_destroy(token);
	delete request;

	binding->tokenPending = false;
	self->activateWithToken(binding->shortcut, QByteArray(tokenString));

	const QVector<Event> deferred = binding->deferred;
	binding->deferred.clear();
	for(Event event : deferred) {
		if(event == Event::Activated)
			self->activateShortcut(binding->shortcut);
		else
			self->releaseShortcut(binding->shortcut);
	}
}
