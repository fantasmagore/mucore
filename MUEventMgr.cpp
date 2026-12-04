#include "MUEventMgr.h"

#include "DatabaseEnv.h"
#include "Field.h"
#include "QueryResult.h"
#include "Log.h"
#include "World.h"
#include "WorldSessionMgr.h"
#include "WorldSession.h"
#include "Player.h"
#include "Chat.h"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <map>
#include <sstream>

namespace
{
    std::vector<MUEventSchedule> s_schedules;
    std::map<std::string, MUEventRuntimeState> s_states;
    std::map<std::string, IMUEventHandler*> s_handlers;
    uint32 s_tickAccumMs = 0;

    // Portable server-wide broadcast — works across AC forks regardless of
    // sWorld->SendServerMessage's exact signature, by sending directly to
    // every connected player's session.
    void BroadcastToServer(std::string const& msg)
    {
        WorldSessionMgr::SessionMap const& sessions = sWorldSessionMgr->GetAllSessions();
        for (WorldSessionMgr::SessionMap::const_iterator itr = sessions.begin(); itr != sessions.end(); ++itr)
        {
            WorldSession* session = itr->second;
            if (!session)
                continue;
            Player* player = session->GetPlayer();
            if (!player || !player->IsInWorld())
                continue;
            ChatHandler(session).SendSysMessage(msg.c_str());
        }
    }


    // -- small time helpers --------------------------------------------------

    // Parses "HH:MM" (24h) into seconds-since-midnight. Returns false on bad format.
    bool ParseHHMM(std::string const& token, uint32& outSec)
    {
        uint32 h = 0, m = 0;
        if (sscanf(token.c_str(), "%u:%u", &h, &m) != 2)
            return false;
        if (h > 23 || m > 59)
            return false;
        outSec = h * 3600 + m * 60;
        return true;
    }

    std::vector<uint32> ParseTimesCsv(std::string const& csv, std::string& error)
    {
        std::vector<uint32> out;
        std::stringstream ss(csv);
        std::string tok;
        while (std::getline(ss, tok, ','))
        {
            // trim whitespace
            tok.erase(0, tok.find_first_not_of(" \t"));
            tok.erase(tok.find_last_not_of(" \t") + 1);
            if (tok.empty())
                continue;

            uint32 sec = 0;
            if (!ParseHHMM(tok, sec))
            {
                error = "Invalid time token '" + tok + "' (expected HH:MM, 24h).";
                return {};
            }
            out.push_back(sec);
        }
        std::sort(out.begin(), out.end());
        return out;
    }

    std::vector<int32> ParseMarksCsv(std::string const& csv)
    {
        std::vector<int32> out;
        std::stringstream ss(csv);
        std::string tok;
        while (std::getline(ss, tok, ','))
        {
            tok.erase(0, tok.find_first_not_of(" \t"));
            tok.erase(tok.find_last_not_of(" \t") + 1);
            if (!tok.empty())
                out.push_back(atoi(tok.c_str()));
        }
        // descending order so we can walk them in countdown order
        std::sort(out.begin(), out.end(), std::greater<int32>());
        return out;
    }

    // Returns seconds-since-midnight (server local / system clock — treated as "server time")
    uint32 SecondsSinceMidnight(time_t t)
    {
        tm* lt = localtime(&t);
        return uint32(lt->tm_hour) * 3600 + uint32(lt->tm_min) * 60 + uint32(lt->tm_sec);
    }

    time_t StartOfDay(time_t t)
    {
        tm* lt = localtime(&t);
        lt->tm_hour = 0;
        lt->tm_min = 0;
        lt->tm_sec = 0;
        return mktime(lt);
    }

    MUEventSchedule* FindSchedule(std::string const& key)
    {
        for (auto& s : s_schedules)
            if (s.eventKey == key)
                return &s;
        return nullptr;
    }

    MUEventRuntimeState* FindState(std::string const& key)
    {
        auto it = s_states.find(key);
        return it != s_states.end() ? &it->second : nullptr;
    }

    void PersistState(MUEventRuntimeState const& st)
    {
        WorldDatabase.DirectExecute(
            "UPDATE mu_event_state SET state = {}, next_start_unix = {}, current_start_unix = {}, "
            "current_end_unix = {}, last_announced_mark = {} WHERE event_key = '{}'",
            uint32(st.state), uint64(st.nextStartUnix), uint64(st.currentStartUnix),
            uint64(st.currentEndUnix), st.lastAnnouncedMark, st.eventKey);
    }

    void LogEvent(std::string const& key, std::string const& action, uint32 accountId, std::string const& detail)
    {
        std::string safeDetail = detail;
        WorldDatabase.EscapeString(safeDetail);
        WorldDatabase.DirectExecute(
            "INSERT INTO mu_event_log (event_key, action, account_id, detail) VALUES ('{}', '{}', {}, '{}')",
            key, action, accountId, safeDetail);
    }

    // Computes the next fire time strictly after `from`, for a given schedule.
    time_t ComputeNextStart(MUEventSchedule const& sched, time_t from)
    {
        if (sched.scheduleType == MUEventScheduleType::FixedTimes)
        {
            if (sched.timesOfDaySec.empty())
                return 0;

            time_t dayStart = StartOfDay(from);
            uint32 nowSec = SecondsSinceMidnight(from);

            for (uint32 tsec : sched.timesOfDaySec)
            {
                if (tsec > nowSec)
                    return dayStart + time_t(tsec);
            }
            // none left today — first slot tomorrow
            return dayStart + 86400 + time_t(sched.timesOfDaySec.front());
        }
        else // Interval
        {
            if (sched.intervalSeconds == 0)
                return 0;

            time_t dayStart = StartOfDay(from);
            time_t anchor = dayStart + time_t(sched.intervalAnchorSec);
            if (anchor > from)
            {
                // anchor itself hasn't happened yet today; walk back to find the
                // most recent fire before anchor (could be previous day) for a clean base
                anchor -= time_t(sched.intervalSeconds) *
                    time_t(std::ceil(double(anchor - from) / double(sched.intervalSeconds)));
            }

            time_t next = anchor;
            while (next <= from)
                next += time_t(sched.intervalSeconds);
            return next;
        }
    }

    void BroadcastCountdown(MUEventSchedule const& sched, int32 secondsRemaining)
    {
        // Minute marks
        for (int32 mark : sched.announceMinMarks)
        {
            int32 markSec = mark * 60;
            if (secondsRemaining == markSec)
            {
                std::string plural = (mark == 1) ? "minute" : "minutes";
                BroadcastToServer("[Event] " + sched.displayName + " starts in " + std::to_string(mark) + " " + plural + "!");
                return;
            }
        }

        // Final per-second countdown
        if (secondsRemaining > 0 && uint32(secondsRemaining) <= sched.announceFinalSec)
        {
            BroadcastToServer("[Event] " + sched.displayName + " starts in " + std::to_string(secondsRemaining) + "...");
        }
    }
}

// ============================================================================
// Loading
// ============================================================================

void LoadMUEventSchedules()
{
    s_schedules.clear();

    QueryResult res = WorldDatabase.Query(
        "SELECT event_key, display_name, schedule_type, times_csv, interval_seconds, interval_anchor_sec, "
        "registration_lead_sec, duration_sec, enabled, announce_min_marks, announce_final_sec "
        "FROM mu_event_schedule");

    if (!res)
    {
        LOG_INFO("module", "[MUEvent] No event schedules found (table empty or missing)");
        return;
    }

    uint32 loaded = 0;
    do
    {
        Field* f = res->Fetch();
        MUEventSchedule sched;
        sched.eventKey = f[0].Get<std::string>();
        sched.displayName = f[1].Get<std::string>();
        sched.scheduleType = MUEventScheduleType(f[2].Get<uint8>());

        std::string parseError;
        if (sched.scheduleType == MUEventScheduleType::FixedTimes)
        {
            sched.timesOfDaySec = ParseTimesCsv(f[3].Get<std::string>(), parseError);
            if (!parseError.empty())
            {
                LOG_ERROR("module", "[MUEvent] {}: {}", sched.eventKey, parseError);
                continue;
            }
        }
        else
        {
            sched.intervalSeconds = f[4].Get<uint32>();
            sched.intervalAnchorSec = f[5].Get<uint32>();
        }

        sched.registrationLeadSec = f[6].Get<uint32>();
        sched.durationSec = f[7].Get<uint32>();
        sched.enabled = f[8].Get<uint8>() != 0;
        sched.announceMinMarks = ParseMarksCsv(f[9].Get<std::string>());
        sched.announceFinalSec = f[10].Get<uint32>();

        s_schedules.push_back(sched);

        if (!FindState(sched.eventKey))
        {
            MUEventRuntimeState st;
            st.eventKey = sched.eventKey;
            st.nextStartUnix = ComputeNextStart(sched, time(nullptr));
            s_states[sched.eventKey] = st;
            PersistState(st);
        }

        ++loaded;
    } while (res->NextRow());

    LOG_INFO("module", "[MUEvent] Loaded {} event schedule(s)", loaded);
}

void RegisterMUEventHandler(IMUEventHandler* handler)
{
    if (!handler)
        return;
    s_handlers[handler->GetKey()] = handler;
}

void UnregisterMUEventHandler(std::string const& eventKey)
{
    s_handlers.erase(eventKey);
}

// ============================================================================
// Tick
// ============================================================================

void UpdateMUEvents(uint32 diffMs)
{
    s_tickAccumMs += diffMs;
    if (s_tickAccumMs < 1000)
        return; // only evaluate once per second
    s_tickAccumMs = 0;

    time_t now = time(nullptr);

    for (auto& sched : s_schedules)
    {
        if (!sched.enabled)
            continue;

        MUEventRuntimeState* st = FindState(sched.eventKey);
        if (!st)
            continue;

        IMUEventHandler* handler = nullptr;
        auto hit = s_handlers.find(sched.eventKey);
        if (hit != s_handlers.end())
            handler = hit->second;

        switch (st->state)
        {
            case MUEventState::Idle:
            {
                if (st->nextStartUnix == 0)
                    st->nextStartUnix = ComputeNextStart(sched, now);

                time_t regOpenAt = st->nextStartUnix - time_t(sched.registrationLeadSec);
                if (now >= regOpenAt)
                {
                    st->state = MUEventState::Registering;
                    st->currentStartUnix = st->nextStartUnix;
                    st->currentEndUnix = st->nextStartUnix + time_t(sched.durationSec);
                    st->lastAnnouncedMark = -1;
                    PersistState(*st);
                    LogEvent(sched.eventKey, "auto_register", 0, "");
                    if (handler)
                        handler->OnRegistrationOpen();
                    BroadcastToServer("[Event] " + sched.displayName + " registration is now open!");
                }
                break;
            }

            case MUEventState::Registering:
            {
                int32 secondsRemaining = int32(st->currentStartUnix - now);
                if (secondsRemaining <= 0)
                {
                    st->state = MUEventState::Active;
                    PersistState(*st);
                    LogEvent(sched.eventKey, "auto_start", 0, "");
                    if (handler)
                        handler->OnEventStart();
                    BroadcastToServer("[Event] " + sched.displayName + " has started!");
                }
                else
                {
                    BroadcastCountdown(sched, secondsRemaining);
                }
                break;
            }

            case MUEventState::Active:
            {
                if (now >= st->currentEndUnix)
                {
                    st->state = MUEventState::Ended;
                    PersistState(*st);
                    LogEvent(sched.eventKey, "auto_end", 0, "");
                    if (handler)
                        handler->OnEventEnd();
                    BroadcastToServer("[Event] " + sched.displayName + " has ended.");
                }
                break;
            }

            case MUEventState::Ended:
            {
                // brief cooldown tick — immediately compute next occurrence and go Idle
                st->nextStartUnix = ComputeNextStart(sched, now);
                st->currentStartUnix = 0;
                st->currentEndUnix = 0;
                st->state = MUEventState::Idle;
                PersistState(*st);
                break;
            }
        }
    }
}

// ============================================================================
// Formatting
// ============================================================================

std::string FormatMUEventTime12h(time_t unixTime)
{
    tm* lt = localtime(&unixTime);
    char buf[16];
    int hour12 = lt->tm_hour % 12;
    if (hour12 == 0)
        hour12 = 12;
    snprintf(buf, sizeof(buf), "%d:%02d %s", hour12, lt->tm_min, lt->tm_hour < 12 ? "AM" : "PM");
    return std::string(buf);
}

std::string FormatMUEventTimeOfDay12h(uint32 secSinceMidnight)
{
    uint32 h = (secSinceMidnight / 3600) % 24;
    uint32 m = (secSinceMidnight / 60) % 60;
    int hour12 = int(h % 12);
    if (hour12 == 0)
        hour12 = 12;
    char buf[16];
    snprintf(buf, sizeof(buf), "%d:%02d %s", hour12, m, h < 12 ? "AM" : "PM");
    return std::string(buf);
}

std::vector<MUEventSchedule> const& GetAllMUEventSchedules()
{
    return s_schedules;
}

MUEventRuntimeState const* GetMUEventRuntimeState(std::string const& eventKey)
{
    return FindState(eventKey);
}

// ============================================================================
// GM / admin control
// ============================================================================

bool MUEvent_SetFixedTimes(std::string const& eventKey, std::string const& timesCsv, std::string& error)
{
    MUEventSchedule* sched = FindSchedule(eventKey);
    if (!sched)
    {
        error = "Unknown event key '" + eventKey + "'.";
        return false;
    }

    std::vector<uint32> times = ParseTimesCsv(timesCsv, error);
    if (!error.empty())
        return false;

    sched->scheduleType = MUEventScheduleType::FixedTimes;
    sched->timesOfDaySec = times;

    std::string safeCsv = timesCsv;
    WorldDatabase.EscapeString(safeCsv);
    WorldDatabase.DirectExecute(
        "UPDATE mu_event_schedule SET schedule_type = 0, times_csv = '{}' WHERE event_key = '{}'",
        safeCsv, eventKey);

    if (MUEventRuntimeState* st = FindState(eventKey))
    {
        st->nextStartUnix = ComputeNextStart(*sched, time(nullptr));
        if (st->state == MUEventState::Idle)
            PersistState(*st);
    }

    LogEvent(eventKey, "gm_settime", 0, timesCsv);
    return true;
}

bool MUEvent_SetInterval(std::string const& eventKey, uint32 intervalSeconds, uint32 anchorSec, std::string& error)
{
    MUEventSchedule* sched = FindSchedule(eventKey);
    if (!sched)
    {
        error = "Unknown event key '" + eventKey + "'.";
        return false;
    }

    if (intervalSeconds == 0)
    {
        error = "Interval must be greater than 0.";
        return false;
    }

    sched->scheduleType = MUEventScheduleType::Interval;
    sched->intervalSeconds = intervalSeconds;
    sched->intervalAnchorSec = anchorSec % 86400;

    WorldDatabase.DirectExecute(
        "UPDATE mu_event_schedule SET schedule_type = 1, interval_seconds = {}, interval_anchor_sec = {} "
        "WHERE event_key = '{}'",
        intervalSeconds, sched->intervalAnchorSec, eventKey);

    if (MUEventRuntimeState* st = FindState(eventKey))
    {
        st->nextStartUnix = ComputeNextStart(*sched, time(nullptr));
        if (st->state == MUEventState::Idle)
            PersistState(*st);
    }

    LogEvent(eventKey, "gm_settime", 0, "interval=" + std::to_string(intervalSeconds) + " anchor=" + std::to_string(anchorSec));
    return true;
}

bool MUEvent_Toggle(std::string const& eventKey, bool enabled, std::string& error)
{
    MUEventSchedule* sched = FindSchedule(eventKey);
    if (!sched)
    {
        error = "Unknown event key '" + eventKey + "'.";
        return false;
    }

    sched->enabled = enabled;
    WorldDatabase.DirectExecute(
        "UPDATE mu_event_schedule SET enabled = {} WHERE event_key = '{}'",
        enabled ? 1 : 0, eventKey);

    LogEvent(eventKey, "gm_toggle", 0, enabled ? "enabled" : "disabled");
    return true;
}

bool MUEvent_ForceStart(std::string const& eventKey, std::string& error)
{
    MUEventSchedule* sched = FindSchedule(eventKey);
    MUEventRuntimeState* st = FindState(eventKey);
    if (!sched || !st)
    {
        error = "Unknown event key '" + eventKey + "'.";
        return false;
    }

    time_t now = time(nullptr);
    st->state = MUEventState::Active;
    st->currentStartUnix = now;
    st->currentEndUnix = now + time_t(sched->durationSec);
    PersistState(*st);
    LogEvent(eventKey, "gm_forcestart", 0, "");

    auto hit = s_handlers.find(eventKey);
    if (hit != s_handlers.end())
        hit->second->OnEventStart();

    BroadcastToServer("[Event] " + sched->displayName + " has started!");
    return true;
}

bool MUEvent_ForceEnd(std::string const& eventKey, std::string& error)
{
    MUEventSchedule* sched = FindSchedule(eventKey);
    MUEventRuntimeState* st = FindState(eventKey);
    if (!sched || !st)
    {
        error = "Unknown event key '" + eventKey + "'.";
        return false;
    }

    st->state = MUEventState::Ended;
    PersistState(*st);
    LogEvent(eventKey, "gm_forceend", 0, "");

    auto hit = s_handlers.find(eventKey);
    if (hit != s_handlers.end())
        hit->second->OnEventEnd();

    BroadcastToServer("[Event] " + sched->displayName + " has ended.");
    return true;
}

bool MUEvent_SetRegistrationLead(std::string const& eventKey, uint32 sec, std::string& error)
{
    MUEventSchedule* sched = FindSchedule(eventKey);
    if (!sched)
    {
        error = "Unknown event key '" + eventKey + "'.";
        return false;
    }

    sched->registrationLeadSec = sec;
    WorldDatabase.DirectExecute(
        "UPDATE mu_event_schedule SET registration_lead_sec = {} WHERE event_key = '{}'", sec, eventKey);
    LogEvent(eventKey, "gm_settime", 0, "reg_lead=" + std::to_string(sec));
    return true;
}

bool MUEvent_SetDuration(std::string const& eventKey, uint32 sec, std::string& error)
{
    MUEventSchedule* sched = FindSchedule(eventKey);
    if (!sched)
    {
        error = "Unknown event key '" + eventKey + "'.";
        return false;
    }

    sched->durationSec = sec;
    WorldDatabase.DirectExecute(
        "UPDATE mu_event_schedule SET duration_sec = {} WHERE event_key = '{}'", sec, eventKey);
    LogEvent(eventKey, "gm_settime", 0, "duration=" + std::to_string(sec));
    return true;
}
