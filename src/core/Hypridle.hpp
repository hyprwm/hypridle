#pragma once

#include <memory>
#include <vector>
#include <sdbus-c++/sdbus-c++.h>
#include <hyprutils/os/FileDescriptor.hpp>
#include <hyprutils/eventLoop/EventLoop.hpp>

#include "wayland.hpp"
#include "ext-idle-notify-v1.hpp"
#include "hyprland-lock-notify-v1.hpp"

#include "../defines.hpp"

class CHypridle {
  public:
    CHypridle();

    struct SIdleListener {
        SP<CCExtIdleNotificationV1>      notification     = nullptr;
        std::string                      onTimeout        = "";
        std::string                      onRestore        = "";
        bool                             ignoreInhibit    = false;
        bool                             onTimeoutFired   = false;
        bool                             idleWasInhibited = false;
        std::string                      conditionCmd     = "";
        int64_t                          conditionRetry   = 0;
        SP<Hyprutils::EventLoop::ITimer> conditionTimer   = nullptr;
        uint64_t                         timeout          = 0;
        bool                             whileLocked      = false; // notification only exists while the session is locked
    };

    struct SDbusInhibitCookie {
        uint32_t    cookie = 0;
        std::string app, reason, ownerID;
    };

    void               run();

    void               onGlobal(void* data, struct wl_registry* registry, uint32_t name, const char* interface, uint32_t version);
    void               onGlobalRemoved(void* data, struct wl_registry* registry, uint32_t name);

    void               onIdled(SIdleListener*);
    void               onResumed(SIdleListener*);
    void               onConditionRetry(SIdleListener*);

    void               onInhibit(bool lock);

    void               onLocked();
    void               onUnlocked();

    SDbusInhibitCookie getDbusInhibitCookie(uint32_t cookie);
    void               registerDbusInhibitCookie(SDbusInhibitCookie& cookie);
    bool               unregisterDbusInhibitCookie(const SDbusInhibitCookie& cookie);
    size_t             unregisterDbusInhibitCookies(const std::string& ownerID);

    void               handleInhibitOnDbusSleep(bool toSleep);
    void               inhibitSleep();
    void               uninhibitSleep();

  private:
    struct SDBusLoopState {
        sdbus::IConnection*                 connection = nullptr;
        SP<Hyprutils::EventLoop::IFDSource> fd;
        SP<Hyprutils::EventLoop::IFDSource> eventFd;
        SP<Hyprutils::EventLoop::ITimer>    timeout;
        bool                                wantsWrite = false;
        std::chrono::microseconds           deadline   = std::chrono::microseconds::max();
    };

    void                                setupDBUS();
    void                                enterEventLoop();

    SP<Hyprutils::EventLoop::IFDSource> addCoreSource(int fd, const char* name, std::function<void(Hyprutils::EventLoop::FdEventMask)>&& callback);
    bool                                processWaylandEvents(bool read);
    bool                                setupDBusLoopState(SDBusLoopState& state, sdbus::IConnection* connection, const char* name);
    void                                processDBusEvents(SDBusLoopState& state);
    void                                updateDBusPollData(SDBusLoopState& state);
    void                                createNotification(SIdleListener& listener);
    void                                destroyNotification(SIdleListener& listener);

    bool    m_isLocked      = false;
    int64_t m_iInhibitLocks = 0;

    enum {
        SLEEP_INHIBIT_NONE,
        SLEEP_INHIBIT_NORMAL,
        SLEEP_INHIBIT_LOCK_NOTIFY,
    } m_inhibitSleepBehavior;

    struct {
        wl_display*                      display          = nullptr;
        SP<CCWlRegistry>                 registry         = nullptr;
        SP<CCWlSeat>                     seat             = nullptr;
        SP<CCHyprlandLockNotifierV1>     lockNotifier     = nullptr;
        SP<CCHyprlandLockNotificationV1> lockNotification = nullptr;
    } m_sWaylandState;

    struct {
        SP<CCExtIdleNotifierV1>    notifier = nullptr;

        std::vector<SIdleListener> listeners;
    } m_sWaylandIdleState;

    struct {
        std::unique_ptr<sdbus::IConnection>          connection;
        std::unique_ptr<sdbus::IConnection>          screenSaverServiceConnection;
        std::unique_ptr<sdbus::IProxy>               login;
        std::vector<std::unique_ptr<sdbus::IObject>> screenSaverObjects;
        std::vector<SDbusInhibitCookie>              inhibitCookies;
        Hyprutils::OS::CFileDescriptor               sleepInhibitFd;
    } m_sDBUSState;

    // last, so the loop and its sources go before the connections they watch
    struct {
        SP<Hyprutils::EventLoop::IEventLoop>        loop;
        SP<Hyprutils::EventLoop::IFDSource>         wayland;
        bool                                        waylandWantsWrite = false;
        SP<Hyprutils::EventLoop::IPostDispatchHook> waylandFlush;
        SP<Hyprutils::EventLoop::IPostDispatchHook> dbusPoll;
        SDBusLoopState                              system;
        SDBusLoopState                              screenSaver;
    } m_sEventLoop;
};

inline std::unique_ptr<CHypridle> g_pHypridle;
