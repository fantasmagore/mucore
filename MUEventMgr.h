#ifndef MU_EVENT_MGR_H
#define MU_EVENT_MGR_H

#include "Define.h"

#include <string>
#include <vector>
#include <functional>

class Player;

enum class MUEventState : uint8
{
    Idle        = 0,  // waiting for next scheduled time
    Registering = 1,  // registration window open, event not started yet
    Active      = 2,  // event is currently running
    Ended       = 3   // just ended, brief cooldown before returning to Idle
};

enum class MUEventScheduleType : uint8
{
    FixedTimes = 0,  // explicit HH:MM list, fires every day at each listed time
    Interval   = 1   // fires every N seconds, offset by an anchor (seconds since midnight)
};

struct MUEventSchedule
{
    std::string eventKey;
    std::string displayName;
    MUEventScheduleType scheduleType = MUEventScheduleType::FixedTimes;
    std::vector<uint32> timesOfDaySec;   // for FixedTimes: seconds-since-midnight for each fire time
    uint32 intervalSeconds = 0;          // for Interval
    uint32 intervalAnchorSec = 0;        // for Interval
    uint32 registrationLeadSec = 300;
    uint32 durationSec = 900;
    bool enabled = true;
    std::vector<int32> announceMinMarks; // e.g. {5,4,3,2,1}
    uint32 announceFinalSec = 30;        // once remaining <= this, broadcast every second
};

struct MUEventRuntimeState
{
    std::string eventKey;
    MUEventState state = MUEventState::Idle;
    time_t nextStartUnix = 0;
    time_t currentStartUnix = 0;
    time_t currentEndUnix = 0;
    int32 lastAnnouncedMark = -1; // minute mark or -2 sentinel for "in final countdown"
};

// Interface concrete events (Blood Castle, Devil Square, Chaos Castle, ...)
// implement. The timer engine only calls these hooks — it has zero
// knowledge of what any individual event actually does.
class IMUEventHandler
{
public:
    virtual ~IMUEventHandler() = default;
    virtual std::string GetKey() const = 0;
    virtual void OnRegistrationOpen() {}
    virtual void OnEventStart() {}
    virtual void OnEventEnd() {}
    virtual bool OnPlayerRegister(Player* /*player*/) { return true; }
};

// ----------------------------------------------------------------------------
// Public API
// ----------------------------------------------------------------------------

void LoadMUEventSchedules();
void RegisterMUEventHandler(IMUEventHandler* handler);
void UnregisterMUEventHandler(std::string const& eventKey);

// Call once per second (e.g. from world update loop / a 1-sec timer).
void UpdateMUEvents(uint32 diffMs);

// Formats a unix timestamp as 12-hour server time, e.g. "9:10 PM"
std::string FormatMUEventTime12h(time_t unixTime);
// Formats seconds-since-midnight as 12-hour, e.g. 76200 -> "9:10 PM"
std::string FormatMUEventTimeOfDay12h(uint32 secSinceMidnight);

std::vector<MUEventSchedule> const& GetAllMUEventSchedules();
MUEventRuntimeState const* GetMUEventRuntimeState(std::string const& eventKey);

// ----------------------------------------------------------------------------
// GM / admin control (used by .muevent commands and later the addon)
// ----------------------------------------------------------------------------

bool MUEvent_SetFixedTimes(std::string const& eventKey, std::string const& timesCsv, std::string& error);
bool MUEvent_SetInterval(std::string const& eventKey, uint32 intervalSeconds, uint32 anchorSec, std::string& error);
bool MUEvent_Toggle(std::string const& eventKey, bool enabled, std::string& error);
bool MUEvent_ForceStart(std::string const& eventKey, std::string& error);
bool MUEvent_ForceEnd(std::string const& eventKey, std::string& error);
bool MUEvent_SetRegistrationLead(std::string const& eventKey, uint32 sec, std::string& error);
bool MUEvent_SetDuration(std::string const& eventKey, uint32 sec, std::string& error);

#endif
