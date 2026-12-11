
#include "Hypridle.hpp"
#include "../helpers/Log.hpp"
#include "../config/ConfigManager.hpp"
#include "csignal"
#include <sys/wait.h>
#include <sys/poll.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <algorithm>
#include <cstring>
#include <hyprutils/os/Process.hpp>

using namespace Hyprutils::EventLoop;

CHypridle::CHypridle() {
    m_sWaylandState.display = wl_display_connect(nullptr);
    if (!m_sWaylandState.display) {
        Debug::log(CRIT, "Couldn't connect to a wayland compositor");
        exit(1);
    }
}

void CHypridle::run() {
    m_sWaylandState.registry = makeShared<CCWlRegistry>((wl_proxy*)wl_display_get_registry(m_sWaylandState.display));
    m_sWaylandState.registry->setGlobal([this](CCWlRegistry* r, uint32_t name, const char* interface, uint32_t version) {
        const std::string IFACE = interface;
        Debug::log(LOG, "  | got iface: {} v{}", IFACE, version);

        if (IFACE == ext_idle_notifier_v1_interface.name) {
            m_sWaylandIdleState.notifier =
                makeShared<CCExtIdleNotifierV1>((wl_proxy*)wl_registry_bind((wl_registry*)r->resource(), name, &ext_idle_notifier_v1_interface, version));
            Debug::log(LOG, "   > Bound to {} v{}", IFACE, version);
        } else if (IFACE == hyprland_lock_notifier_v1_interface.name) {
            m_sWaylandState.lockNotifier =
                makeShared<CCHyprlandLockNotifierV1>((wl_proxy*)wl_registry_bind((wl_registry*)r->resource(), name, &hyprland_lock_notifier_v1_interface, version));
            Debug::log(LOG, "   > Bound to {} v{}", IFACE, version);
        } else if (IFACE == wl_seat_interface.name) {
            if (m_sWaylandState.seat) {
                Debug::log(WARN, "Hypridle does not support multi-seat configurations. Only binding to the first seat.");
                return;
            }

            m_sWaylandState.seat = makeShared<CCWlSeat>((wl_proxy*)wl_registry_bind((wl_registry*)r->resource(), name, &wl_seat_interface, version));
            Debug::log(LOG, "   > Bound to {} v{}", IFACE, version);
        }
    });

    m_sWaylandState.registry->setGlobalRemove([](CCWlRegistry* r, uint32_t name) { Debug::log(LOG, "  | removed iface {}", name); });

    wl_display_roundtrip(m_sWaylandState.display);

    if (!m_sWaylandIdleState.notifier) {
        Debug::log(CRIT, "Couldn't bind to ext-idle-notifier-v1, does your compositor support it?");
        exit(1);
    }

    static const auto IGNOREWAYLANDINHIBIT = g_pConfigManager->getValue<Hyprlang::INT>("general:ignore_wayland_inhibit");

    const auto        RULES = g_pConfigManager->getRules();
    m_sWaylandIdleState.listeners.resize(RULES.size());

    Debug::log(LOG, "found {} rules", RULES.size());

    for (size_t i = 0; i < RULES.size(); ++i) {
        auto&       l   = m_sWaylandIdleState.listeners[i];
        const auto& r   = RULES[i];
        l.onRestore      = r.onResume;
        l.onTimeout      = r.onTimeout;
        l.ignoreInhibit  = r.ignoreInhibit;
        l.conditionCmd   = r.conditionCmd;
        l.conditionRetry = r.conditionRetry;

        if (*IGNOREWAYLANDINHIBIT || r.ignoreInhibit)
            l.notification =
                makeShared<CCExtIdleNotificationV1>(m_sWaylandIdleState.notifier->sendGetInputIdleNotification(r.timeout * 1000 /* ms */, m_sWaylandState.seat->resource()));
        else
            l.notification =
                makeShared<CCExtIdleNotificationV1>(m_sWaylandIdleState.notifier->sendGetIdleNotification(r.timeout * 1000 /* ms */, m_sWaylandState.seat->resource()));

        l.notification->setData(&m_sWaylandIdleState.listeners[i]);

        l.notification->setIdled([this](CCExtIdleNotificationV1* n) { onIdled((CHypridle::SIdleListener*)n->data()); });
        l.notification->setResumed([this](CCExtIdleNotificationV1* n) { onResumed((CHypridle::SIdleListener*)n->data()); });
    }

    wl_display_roundtrip(m_sWaylandState.display);

    if (m_sWaylandState.lockNotifier) {
        m_sWaylandState.lockNotification = makeShared<CCHyprlandLockNotificationV1>(m_sWaylandState.lockNotifier->sendGetLockNotification());
        m_sWaylandState.lockNotification->setLocked([this](CCHyprlandLockNotificationV1* n) { onLocked(); });
        m_sWaylandState.lockNotification->setUnlocked([this](CCHyprlandLockNotificationV1* n) { onUnlocked(); });
    }

    Debug::log(LOG, "wayland done, registering dbus");

    try {
        m_sDBUSState.connection = sdbus::createSystemBusConnection();
    } catch (std::exception& e) {
        Debug::log(CRIT, "Couldn't create the dbus connection ({})", e.what());
        exit(1);
    }

    if (!m_sWaylandState.lockNotifier)
        Debug::log(WARN,
                   "Compositor is missing hyprland-lock-notify-v1!\n"
                   "general:inhibit_sleep=3, general:on_lock_cmd and general:on_unlock_cmd will not work.");

    static const auto INHIBIT  = g_pConfigManager->getValue<Hyprlang::INT>("general:inhibit_sleep");
    static const auto SLEEPCMD = g_pConfigManager->getValue<Hyprlang::STRING>("general:before_sleep_cmd");
    static const auto LOCKCMD  = g_pConfigManager->getValue<Hyprlang::STRING>("general:lock_cmd");

    switch (*INHIBIT) {
        case 0: // disabled
            m_inhibitSleepBehavior = SLEEP_INHIBIT_NONE;
            break;
        case 1: // enabled
            m_inhibitSleepBehavior = SLEEP_INHIBIT_NORMAL;
            break;
        case 2: { // auto (enable, but wait until locked if before_sleep_cmd contains hyprlock, or loginctl lock-session and lock_cmd contains hyprlock.)
            if (m_sWaylandState.lockNotifier && std::string{*SLEEPCMD}.contains("hyprlock"))
                m_inhibitSleepBehavior = SLEEP_INHIBIT_LOCK_NOTIFY;
            else if (m_sWaylandState.lockNotifier && std::string{*LOCKCMD}.contains("hyprlock") && std::string{*SLEEPCMD}.contains("lock-session"))
                m_inhibitSleepBehavior = SLEEP_INHIBIT_LOCK_NOTIFY;
            else
                m_inhibitSleepBehavior = SLEEP_INHIBIT_NORMAL;
        } break;
        case 3: // wait until locked
            if (m_sWaylandState.lockNotifier)
                m_inhibitSleepBehavior = SLEEP_INHIBIT_LOCK_NOTIFY;
            break;
        default: Debug::log(ERR, "Invalid inhibit_sleep value: {}", *INHIBIT); break;
    }

    switch (m_inhibitSleepBehavior) {
        case SLEEP_INHIBIT_NONE: Debug::log(LOG, "Sleep inhibition disabled"); break;
        case SLEEP_INHIBIT_NORMAL: Debug::log(LOG, "Sleep inhibition enabled"); break;
        case SLEEP_INHIBIT_LOCK_NOTIFY: Debug::log(LOG, "Sleep inhibition enabled - inhibiting until the wayland session gets locked"); break;
    }

    setupDBUS();
    if (m_inhibitSleepBehavior != SLEEP_INHIBIT_NONE)
        inhibitSleep();
    enterEventLoop();
}

static int64_t nowMonotonic() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

static bool runConditionCmd(const std::string& cmd) {
    Debug::log(LOG, "Running condition_cmd: {}", cmd);

    Hyprutils::OS::CProcess proc("/bin/sh", {"-c", cmd});
    if (!proc.runSync()) {
        Debug::log(ERR, "Failed to run condition_cmd: {}", cmd);
        return false;
    }

    const int exitCode = proc.exitCode();
    Debug::log(LOG, "condition_cmd exited with {}", exitCode);
    return exitCode == 0;
}

static void spawn(const std::string& args);

SP<IFDSource> CHypridle::addCoreSource(int fd, const char* name, std::function<void(FdEventMask)>&& callback) {
    // the library keeps owning its fd, the event loop owns a duplicate
    Hyprutils::OS::CFileDescriptor duplicated{fcntl(fd, F_DUPFD_CLOEXEC, 0)};
    if (!duplicated.isValid()) {
        Debug::log(CRIT, "[core] Couldn't duplicate the {} fd: {}", name, strerror(errno));
        return nullptr;
    }

    auto source = m_sEventLoop.loop->addFD(std::move(duplicated), eEventMask::READABLE, [name, callback = std::move(callback)](IFDSource& self, FdEventMask events) {
        callback(events);

        if (!(events & (eEventMask::HUP | eEventMask::ERROR)))
            return;

        Debug::log(CRIT, "[core] Disconnected from {}", name);
        exit(1);
    });

    if (!source) {
        Debug::log(CRIT, "[core] Couldn't add the {} fd to the event loop: {}", name, source.error());
        return nullptr;
    }

    return *source;
}

bool CHypridle::processWaylandEvents(bool read) {
    const auto DISPLAY = m_sWaylandState.display;

    if (read) {
        if (wl_display_prepare_read(DISPLAY) == 0) {
            if (wl_display_read_events(DISPLAY) < 0) {
                Debug::log(CRIT, "[core] Wayland read failed: {}", strerror(errno));
                return false;
            }
        } else if (errno != EAGAIN) {
            Debug::log(CRIT, "[core] Wayland prepare read failed: {}", strerror(errno));
            return false;
        }
        // EAGAIN means there are already queued events, dispatch them below
    }

    int  dispatched = 0;
    bool wantsWrite = false;
    do {
        dispatched = wl_display_dispatch_pending(DISPLAY);
        if (dispatched < 0) {
            Debug::log(CRIT, "[core] Wayland dispatch failed: {}", strerror(errno));
            return false;
        }

        wantsWrite = wl_display_flush(DISPLAY) < 0;
        if (wantsWrite && errno != EAGAIN) {
            Debug::log(CRIT, "[core] Wayland flush failed: {}", strerror(errno));
            return false;
        }
    } while (dispatched > 0);

    // a full socket keeps the rest of the requests buffered, flush them once it drains
    if (!m_sEventLoop.wayland || wantsWrite == m_sEventLoop.waylandWantsWrite)
        return true;

    const FdEventMask MASK = wantsWrite ? eEventMask::READABLE | eEventMask::WRITABLE : FdEventMask{eEventMask::READABLE};
    if (const auto RESULT = m_sEventLoop.wayland->setMask(MASK); !RESULT) {
        Debug::log(CRIT, "[core] Couldn't update the Wayland event mask: {}", RESULT.error());
        return false;
    }

    m_sEventLoop.waylandWantsWrite = wantsWrite;
    return true;
}

bool CHypridle::setupDBusLoopState(SDBusLoopState& state, sdbus::IConnection* connection, const char* name) {
    state.connection = connection;

    const auto POLLDATA = connection->getEventLoopPollData();

    state.fd = addCoreSource(POLLDATA.fd, name, [this, &state](FdEventMask events) {
        if (events & (eEventMask::READABLE | eEventMask::WRITABLE))
            processDBusEvents(state);
    });

    // signalled by sdbus-c++ when messages got queued up outside of our processing, e.g. during a sync call
    state.eventFd = addCoreSource(POLLDATA.eventFd, name, [this, &state](FdEventMask events) {
        if (events & eEventMask::READABLE)
            processDBusEvents(state);
    });

    state.timeout = m_sEventLoop.loop->addTimer(std::nullopt, [this, &state](ITimer&) {
        // re-armed by the poll data refresh after this dispatch
        state.deadline = std::chrono::microseconds::max();
        processDBusEvents(state);
    });

    return state.fd && state.eventFd;
}

void CHypridle::processDBusEvents(SDBusLoopState& state) {
    try {
        while (state.connection->processPendingEvent()) {
            ;
        }
    } catch (const sdbus::Error& e) {
        Debug::log(CRIT, "[core] D-Bus processing failed: {}", e.what());
        exit(1);
    }
}

void CHypridle::updateDBusPollData(SDBusLoopState& state) {
    // sd-bus wants its poll data refreshed before every sleep: queued writes need
    // writability, and pending method call timeouts or already read messages need a wakeup
    sdbus::IConnection::PollData pollData;
    try {
        pollData = state.connection->getEventLoopPollData();
    } catch (const sdbus::Error& e) {
        Debug::log(CRIT, "[core] Couldn't get the D-Bus poll data: {}", e.what());
        exit(1);
    }

    if (const bool WANTS_WRITE = pollData.events & POLLOUT; WANTS_WRITE != state.wantsWrite) {
        const FdEventMask MASK = WANTS_WRITE ? eEventMask::READABLE | eEventMask::WRITABLE : FdEventMask{eEventMask::READABLE};
        if (const auto RESULT = state.fd->setMask(MASK); !RESULT) {
            Debug::log(CRIT, "[core] Couldn't update the D-Bus event mask: {}", RESULT.error());
            exit(1);
        }

        state.wantsWrite = WANTS_WRITE;
    }

    if (pollData.timeout == state.deadline)
        return;

    state.deadline = pollData.timeout;

    const auto                                         RELATIVE = pollData.getRelativeTimeout();
    std::optional<std::chrono::steady_clock::duration> timeout;
    if (RELATIVE != std::chrono::microseconds::max())
        timeout = std::chrono::duration_cast<std::chrono::steady_clock::duration>(RELATIVE);

    state.timeout->updateTimeout(timeout);
}

void CHypridle::enterEventLoop() {
    auto loop = IEventLoop::create();
    if (!loop) {
        Debug::log(CRIT, "[core] Couldn't create the event loop ({})", loop.error());
        exit(1);
    }

    m_sEventLoop.loop = *loop;

    m_sEventLoop.wayland = addCoreSource(wl_display_get_fd(m_sWaylandState.display), "Wayland", [this](FdEventMask events) {
        if (!(events & (eEventMask::READABLE | eEventMask::WRITABLE)))
            return;

        if (!processWaylandEvents(sc<bool>(events & eEventMask::READABLE)))
            exit(1);
    });

    bool dbusOk = setupDBusLoopState(m_sEventLoop.system, m_sDBUSState.connection.get(), "D-Bus system bus");
    if (m_sDBUSState.screenSaverServiceConnection)
        dbusOk = setupDBusLoopState(m_sEventLoop.screenSaver, m_sDBUSState.screenSaverServiceConnection.get(), "D-Bus session bus") && dbusOk;

    if (!m_sEventLoop.wayland || !dbusOk) {
        Debug::log(CRIT, "[core] Couldn't set up the event loop");
        exit(1);
    }

    // whatever the callbacks queued up, dispatch and flush before going to sleep
    m_sEventLoop.waylandFlush = m_sEventLoop.loop->addPostDispatch([this] {
        if (!processWaylandEvents(false))
            exit(1);
    });

    // last, Wayland events can emit D-Bus signals
    m_sEventLoop.dbusPoll = m_sEventLoop.loop->addPostDispatch([this] {
        updateDBusPollData(m_sEventLoop.system);

        if (m_sEventLoop.screenSaver.connection)
            updateDBusPollData(m_sEventLoop.screenSaver);
    });

    // Check condition_cmd retries for pending listeners
    m_sEventLoop.conditionRetry = m_sEventLoop.loop->addTimer(std::chrono::seconds(5), [this](ITimer& self) {
        const auto now = nowMonotonic();
        for (auto& l : m_sWaylandIdleState.listeners) {
            if (!l.conditionPending || now < l.conditionRetryAt)
                continue;

            Debug::log(LOG, "Retrying condition_cmd for rule {:x}", (uintptr_t)&l);
            if (runConditionCmd(l.conditionCmd)) {
                l.conditionPending = false;
                l.onTimeoutFired = true;
                Debug::log(LOG, "Condition met, running {}", l.onTimeout);
                spawn(l.onTimeout);
            } else {
                l.conditionRetryAt = now + l.conditionRetry;
                Debug::log(LOG, "Condition still not met, retrying in {}s", l.conditionRetry);
            }
        }

        self.updateTimeout(std::chrono::seconds(5));
    });

    updateDBusPollData(m_sEventLoop.system);
    if (m_sEventLoop.screenSaver.connection)
        updateDBusPollData(m_sEventLoop.screenSaver);

    if (const auto RESULT = m_sEventLoop.loop->enterLoop(); !RESULT)
        Debug::log(CRIT, "[core] Event loop failed: {}", RESULT.error());

    Debug::log(ERR, "[core] Terminated");
    exit(1);
}

static void spawn(const std::string& args) {
    Debug::log(LOG, "Executing {}", args);

    Hyprutils::OS::CProcess proc("/bin/sh", {"-c", args});
    if (!proc.runAsync()) {
        Debug::log(ERR, "Failed run \"{}\"", args);
        return;
    }

    Debug::log(LOG, "Process Created with pid {}", proc.pid());
}

void CHypridle::onIdled(SIdleListener* pListener) {
    Debug::log(LOG, "Idled: rule {:x}", (uintptr_t)pListener);
    if (g_pHypridle->m_iInhibitLocks > 0 && !pListener->ignoreInhibit) {
        Debug::log(LOG, "Ignoring from onIdled(), inhibit locks: {}", g_pHypridle->m_iInhibitLocks);
        // The notification won't send idled again before a resume, so onInhibit() re-arms it once the inhibitors are gone.
        pListener->idleWasInhibited = true;
        return;
    }

    if (pListener->onTimeout.empty()) {
        Debug::log(LOG, "Ignoring, onTimeout is empty.");
        return;
    }

    // Check condition_cmd before firing on-timeout
    if (!pListener->conditionCmd.empty()) {
        if (!runConditionCmd(pListener->conditionCmd)) {
            if (pListener->conditionRetry > 0) {
                Debug::log(LOG, "condition_cmd blocked on-timeout, retrying in {}s", pListener->conditionRetry);
                pListener->conditionPending = true;
                pListener->conditionRetryAt = nowMonotonic() + pListener->conditionRetry;
            } else {
                Debug::log(LOG, "condition_cmd blocked on-timeout, no retry configured");
            }
            return;
        }
    }

    Debug::log(LOG, "Running {}", pListener->onTimeout);
    pListener->onTimeoutFired = true;
    spawn(pListener->onTimeout);
}

void CHypridle::onResumed(SIdleListener* pListener) {
    Debug::log(LOG, "Resumed: rule {:x}", (uintptr_t)pListener);
    pListener->idleWasInhibited = false;

    // Any input means the user is no longer idle for *any* rule, so cancel all
    // pending condition retries, not just this listener's.
    for (auto& l : m_sWaylandIdleState.listeners)
        l.conditionPending = false;

    // If on-timeout never actually executed (was inhibited), skip on-resume too
    if (!pListener->onTimeoutFired) {
        Debug::log(LOG, "Skipping onResumed: onTimeout was inhibited for rule {:x}", (uintptr_t)pListener);
        return;
    }

    pListener->onTimeoutFired = false;

    if (pListener->onRestore.empty()) {
        Debug::log(LOG, "Ignoring, onRestore is empty.");
        return;
    }

    Debug::log(LOG, "Running {}", pListener->onRestore);
    spawn(pListener->onRestore);
}

void CHypridle::onInhibit(bool lock) {
    m_iInhibitLocks += lock ? 1 : -1;

    if (m_iInhibitLocks < 0) {
        Debug::log(WARN, "BUG THIS: inhibit locks < 0: {}", m_iInhibitLocks);
        m_iInhibitLocks = 0;
    }

    if (m_iInhibitLocks == 0) {
        static const auto IGNOREWAYLANDINHIBIT = g_pConfigManager->getValue<Hyprlang::INT>("general:ignore_wayland_inhibit");

        const auto        RULES = g_pConfigManager->getRules();
        for (size_t i = 0; i < RULES.size(); ++i) {
            auto&       l = m_sWaylandIdleState.listeners[i];
            const auto& r = RULES[i];

            // Only re-arm listeners whose idled event was swallowed by an inhibitor. Recreating a listener whose on-timeout already ran would drop
            // its pending resumed event (a new notification starts out non-idle), so its on-resume would never run.
            if (!l.idleWasInhibited)
                continue;

            Debug::log(LOG, "Re-arming rule {:x}, its idle was inhibited", (uintptr_t)&l);
            l.idleWasInhibited = false;
            l.notification->sendDestroy();

            if (*IGNOREWAYLANDINHIBIT || r.ignoreInhibit)
                l.notification =
                    makeShared<CCExtIdleNotificationV1>(m_sWaylandIdleState.notifier->sendGetInputIdleNotification(r.timeout * 1000 /* ms */, m_sWaylandState.seat->resource()));
            else
                l.notification =
                    makeShared<CCExtIdleNotificationV1>(m_sWaylandIdleState.notifier->sendGetIdleNotification(r.timeout * 1000 /* ms */, m_sWaylandState.seat->resource()));

            l.notification->setData(&m_sWaylandIdleState.listeners[i]);

            l.notification->setIdled([this](CCExtIdleNotificationV1* n) { onIdled((CHypridle::SIdleListener*)n->data()); });
            l.notification->setResumed([this](CCExtIdleNotificationV1* n) { onResumed((CHypridle::SIdleListener*)n->data()); });
        }
    }

    Debug::log(LOG, "Inhibit locks: {}", m_iInhibitLocks);
}

void CHypridle::onLocked() {
    Debug::log(LOG, "Wayland session got locked");
    m_isLocked = true;

    static const auto LOCKCMD = g_pConfigManager->getValue<Hyprlang::STRING>("general:on_lock_cmd");
    if (!std::string{*LOCKCMD}.empty())
        spawn(*LOCKCMD);

    if (m_sDBUSState.screenSaverObjects.size() > 0) {
        auto obj = m_sDBUSState.screenSaverObjects[0].get();

        obj->emitSignal("ActiveChanged")
            .onInterface("org.freedesktop.ScreenSaver")
            .withArguments(true);
    }

    if (m_inhibitSleepBehavior == SLEEP_INHIBIT_LOCK_NOTIFY)
        uninhibitSleep();
}

void CHypridle::onUnlocked() {
    Debug::log(LOG, "Wayland session got unlocked");
    m_isLocked = false;

    if (m_sDBUSState.screenSaverObjects.size() > 0) {
        auto obj = m_sDBUSState.screenSaverObjects[0].get();

        obj->emitSignal("ActiveChanged")
            .onInterface("org.freedesktop.ScreenSaver")
            .withArguments(false);
    }

    if (m_inhibitSleepBehavior == SLEEP_INHIBIT_LOCK_NOTIFY)
        inhibitSleep();

    static const auto UNLOCKCMD = g_pConfigManager->getValue<Hyprlang::STRING>("general:on_unlock_cmd");
    if (!std::string{*UNLOCKCMD}.empty())
        spawn(*UNLOCKCMD);
}

CHypridle::SDbusInhibitCookie CHypridle::getDbusInhibitCookie(uint32_t cookie) {
    for (auto& c : m_sDBUSState.inhibitCookies) {
        if (c.cookie == cookie)
            return c;
    }

    return {};
}

void CHypridle::registerDbusInhibitCookie(CHypridle::SDbusInhibitCookie& cookie) {
    m_sDBUSState.inhibitCookies.push_back(cookie);
}

bool CHypridle::unregisterDbusInhibitCookie(const CHypridle::SDbusInhibitCookie& cookie) {
    const auto IT = std::ranges::find_if(m_sDBUSState.inhibitCookies, [&cookie](const CHypridle::SDbusInhibitCookie& item) { return item.cookie == cookie.cookie; });

    if (IT == m_sDBUSState.inhibitCookies.end())
        return false;

    m_sDBUSState.inhibitCookies.erase(IT);
    return true;
}

size_t CHypridle::unregisterDbusInhibitCookies(const std::string& ownerID) {
    return std::erase_if(m_sDBUSState.inhibitCookies, [&ownerID](const CHypridle::SDbusInhibitCookie& item) { return item.ownerID == ownerID; });
}

static void handleDbusLogin(sdbus::Message msg) {
    // lock & unlock
    static const auto LOCKCMD   = g_pConfigManager->getValue<Hyprlang::STRING>("general:lock_cmd");
    static const auto UNLOCKCMD = g_pConfigManager->getValue<Hyprlang::STRING>("general:unlock_cmd");

    Debug::log(LOG, "Got dbus .Session");

    const std::string MEMBER = msg.getMemberName();
    if (MEMBER == "Lock") {
        Debug::log(LOG, "Got Lock from dbus");

        if (!std::string{*LOCKCMD}.empty()) {
            Debug::log(LOG, "Locking with {}", *LOCKCMD);
            spawn(*LOCKCMD);
        }
    } else if (MEMBER == "Unlock") {
        Debug::log(LOG, "Got Unlock from dbus");

        if (!std::string{*UNLOCKCMD}.empty()) {
            Debug::log(LOG, "Unlocking with {}", *UNLOCKCMD);
            spawn(*UNLOCKCMD);
        }
    }
}

static void handleDbusSleep(sdbus::Message msg) {
    const std::string MEMBER = msg.getMemberName();

    if (MEMBER != "PrepareForSleep")
        return;

    bool toSleep = true;
    msg >> toSleep;

    static const auto SLEEPCMD      = g_pConfigManager->getValue<Hyprlang::STRING>("general:before_sleep_cmd");
    static const auto AFTERSLEEPCMD = g_pConfigManager->getValue<Hyprlang::STRING>("general:after_sleep_cmd");

    Debug::log(LOG, "Got PrepareForSleep from dbus with sleep {}", toSleep);

    std::string cmd = toSleep ? *SLEEPCMD : *AFTERSLEEPCMD;

    if (!toSleep)
        g_pHypridle->handleInhibitOnDbusSleep(toSleep);

    if (!cmd.empty())
        spawn(cmd);

    if (toSleep)
        g_pHypridle->handleInhibitOnDbusSleep(toSleep);
}

static void handleDbusBlockInhibits(const std::string& inhibits) {
    static auto inhibited = false;
    // BlockInhibited is a colon separated list of inhibit types. Wrapping in additional colons allows for easier checking if there are active inhibits we are interested in
    auto inhibits_ = ":" + inhibits + ":";
    if (inhibits_.contains(":idle:")) {
        if (!inhibited) {
            inhibited = true;
            Debug::log(LOG, "systemd idle inhibit active");
            g_pHypridle->onInhibit(true);
        }
    } else if (inhibited) {
        inhibited = false;
        Debug::log(LOG, "systemd idle inhibit inactive");
        g_pHypridle->onInhibit(false);
    }
}

static void handleDbusBlockInhibitsPropertyChanged(sdbus::Message msg) {
    std::string                           interface;
    std::map<std::string, sdbus::Variant> changedProperties;
    msg >> interface >> changedProperties;
    if (changedProperties.contains("BlockInhibited")) {
        handleDbusBlockInhibits(changedProperties["BlockInhibited"].get<std::string>());
    }
}

static uint32_t handleDbusScreensaver(std::string app, std::string reason, uint32_t cookie, bool inhibit, const char* sender) {
    std::string ownerID = sender;
    bool cookieFound = false;

    if (!inhibit) {
        Debug::log(TRACE, "Read uninhibit cookie: {}", cookie);
        const auto COOKIE = g_pHypridle->getDbusInhibitCookie(cookie);
        if (COOKIE.cookie == 0) {
            Debug::log(WARN, "No cookie in uninhibit");
        } else {
            app     = COOKIE.app;
            reason  = COOKIE.reason;
            ownerID = COOKIE.ownerID;
            cookieFound = true;

            if (!g_pHypridle->unregisterDbusInhibitCookie(COOKIE))
                Debug::log(WARN, "BUG THIS: attempted to unregister unknown cookie");
        }
    }

    Debug::log(LOG, "ScreenSaver inhibit: {} dbus message from {} (owner: {}) with content {}", inhibit, app, ownerID, reason);

    if (inhibit)
        g_pHypridle->onInhibit(true);
    else if (cookieFound)
        g_pHypridle->onInhibit(false);

    static uint32_t cookieID = 1337;

    if (inhibit) {
        auto cookie = CHypridle::SDbusInhibitCookie{.cookie = cookieID, .app = app, .reason = reason, .ownerID = ownerID};

        Debug::log(LOG, "Cookie {} sent", cookieID);

        g_pHypridle->registerDbusInhibitCookie(cookie);

        return cookieID++;
    }

    return 0;
}

static void handleDbusNameOwnerChanged(sdbus::Message msg) {
    std::string name, oldOwner, newOwner;
    msg >> name >> oldOwner >> newOwner;

    if (!newOwner.empty())
        return;

    size_t removed = g_pHypridle->unregisterDbusInhibitCookies(oldOwner);
    if (removed > 0) {
        Debug::log(LOG, "App with owner {} disconnected", oldOwner);
        for (size_t i = 0; i < removed; i++)
            g_pHypridle->onInhibit(false);
    }
}

void CHypridle::setupDBUS() {
    static const auto IGNOREDBUSINHIBIT    = g_pConfigManager->getValue<Hyprlang::INT>("general:ignore_dbus_inhibit");
    static const auto IGNORESYSTEMDINHIBIT = g_pConfigManager->getValue<Hyprlang::INT>("general:ignore_systemd_inhibit");

    auto              systemConnection = sdbus::createSystemBusConnection();
    auto              proxy            = sdbus::createProxy(*systemConnection, sdbus::ServiceName{"org.freedesktop.login1"}, sdbus::ObjectPath{"/org/freedesktop/login1"});
    sdbus::ObjectPath path;

    try {
        proxy->callMethod("GetSession").onInterface("org.freedesktop.login1.Manager").withArguments(std::string{"auto"}).storeResultsTo(path);

        m_sDBUSState.connection->addMatch("type='signal',path='" + path + "',interface='org.freedesktop.login1.Session'", ::handleDbusLogin);
        m_sDBUSState.connection->addMatch("type='signal',path='/org/freedesktop/login1',interface='org.freedesktop.login1.Manager'", ::handleDbusSleep);
        m_sDBUSState.login = sdbus::createProxy(*m_sDBUSState.connection, sdbus::ServiceName{"org.freedesktop.login1"}, sdbus::ObjectPath{"/org/freedesktop/login1"});
    } catch (std::exception& e) { Debug::log(WARN, "Couldn't connect to logind service ({})", e.what()); }

    Debug::log(LOG, "Using dbus path {}", path.c_str());

    if (!*IGNORESYSTEMDINHIBIT) {
        m_sDBUSState.connection->addMatch("type='signal',path='/org/freedesktop/login1',interface='org.freedesktop.DBus.Properties'", ::handleDbusBlockInhibitsPropertyChanged);

        try {
            std::string value = (proxy->getProperty("BlockInhibited").onInterface("org.freedesktop.login1.Manager")).get<std::string>();
            handleDbusBlockInhibits(value);
        } catch (std::exception& e) { Debug::log(WARN, "Couldn't retrieve current systemd inhibits ({})", e.what()); }
    }

    if (!*IGNOREDBUSINHIBIT) {
        // attempt to register as ScreenSaver
        std::string paths[] = {
            "/org/freedesktop/ScreenSaver",
            "/ScreenSaver",
        };

        try {
            m_sDBUSState.screenSaverServiceConnection = sdbus::createSessionBusConnection(sdbus::ServiceName{"org.freedesktop.ScreenSaver"});

            for (const std::string& path : paths) {
                try {
                    auto obj = sdbus::createObject(*m_sDBUSState.screenSaverServiceConnection, sdbus::ObjectPath{path});

                    obj->addVTable(sdbus::registerMethod("Inhibit").implementedAs([object = obj.get()](std::string s1, std::string s2) {
                           return handleDbusScreensaver(s1, s2, 0, true, object->getCurrentlyProcessedMessage().getSender());
                       }),
                                   sdbus::registerMethod("UnInhibit").implementedAs([object = obj.get()](uint32_t c) {
                                       handleDbusScreensaver("", "", c, false, object->getCurrentlyProcessedMessage().getSender());
                                   }),
                                   sdbus::registerMethod("GetActive").implementedAs([]() {
                                       return g_pHypridle->m_isLocked;
                                   }),
                                   sdbus::registerSignal("ActiveChanged").withParameters<bool>()
                                )
                        .forInterface(sdbus::InterfaceName{"org.freedesktop.ScreenSaver"});

                    m_sDBUSState.screenSaverObjects.push_back(std::move(obj));
                } catch (std::exception& e) { Debug::log(ERR, "Failed registering for {}, perhaps taken?\nerr: {}", path, e.what()); }
            }

            m_sDBUSState.screenSaverServiceConnection->addMatch("type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged'",
                                                                ::handleDbusNameOwnerChanged);
        } catch (sdbus::Error& e) {
            if (e.getName() == sdbus::Error::Name{"org.freedesktop.DBus.Error.FileExists"}) {
                Debug::log(ERR, "Another service is already providing the org.freedesktop.ScreenSaver interface");
                Debug::log(ERR, "Is hypridle already running?");
            } else
                Debug::log(ERR, "Failed to connect to ScreenSaver service\nerr: {}", e.what());
        }
    }

    systemConnection.reset();
}

void CHypridle::handleInhibitOnDbusSleep(bool toSleep) {
    if (m_inhibitSleepBehavior == SLEEP_INHIBIT_NONE ||     //
        m_inhibitSleepBehavior == SLEEP_INHIBIT_LOCK_NOTIFY // Sleep inhibition handled via onLocked/onUnlocked
    )
        return;

    if (!toSleep)
        inhibitSleep();
    else
        uninhibitSleep();
}

void CHypridle::inhibitSleep() {
    if (!m_sDBUSState.login) {
        Debug::log(WARN, "Can't inhibit sleep. Dbus logind interface is not available.");
        return;
    }

    if (m_sDBUSState.sleepInhibitFd.isValid()) {
        Debug::log(WARN, "Called inhibitSleep, but previous sleep inhibitor is still active!");
        m_sDBUSState.sleepInhibitFd.reset();
    }

    auto method = m_sDBUSState.login->createMethodCall(sdbus::InterfaceName{"org.freedesktop.login1.Manager"}, sdbus::MethodName{"Inhibit"});
    method << "sleep";
    method << "hypridle";
    method << "Hypridle wants to delay sleep until it's before_sleep handling is done.";
    method << "delay";

    try {
        auto reply = m_sDBUSState.login->callMethod(method);

        if (!reply || !reply.isValid()) {
            Debug::log(ERR, "Failed to inhibit sleep");
            return;
        }

        if (reply.isEmpty()) {
            Debug::log(ERR, "Failed to inhibit sleep, empty reply");
            return;
        }

        sdbus::UnixFd fd;
        // This calls dup on the fd, no F_DUPFD_CLOEXEC :(
        // There seems to be no way to get the file descriptor out of the reply other than that.
        reply >> fd;

        // Setting the O_CLOEXEC flag does not work for some reason. Instead we make our own dupe and close the one from UnixFd.
        auto immidiateFD            = Hyprutils::OS::CFileDescriptor(fd.release());
        m_sDBUSState.sleepInhibitFd = immidiateFD.duplicate(F_DUPFD_CLOEXEC);
        immidiateFD.reset(); // close the fd that was opened with dup

        Debug::log(LOG, "Inhibited sleep with fd {}", m_sDBUSState.sleepInhibitFd.get());
    } catch (const std::exception& e) { Debug::log(ERR, "Failed to inhibit sleep ({})", e.what()); }
}

void CHypridle::uninhibitSleep() {
    if (!m_sDBUSState.sleepInhibitFd.isValid()) {
        Debug::log(ERR, "No sleep inhibitor fd to release");
        return;
    }

    Debug::log(LOG, "Releasing the sleep inhibitor!");
    m_sDBUSState.sleepInhibitFd.reset();
}
