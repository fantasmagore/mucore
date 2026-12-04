// MUEventCommands.cpp
// .muevent GM/admin command set — wire this into your existing command
// script registration the same way your other .mu* commands are registered.

#include "MUEventMgr.h"

#include "Chat.h"
#include "Player.h"
#include "ScriptMgr.h"

#include <sstream>

using namespace Acore::ChatCommands;

namespace
{
    std::string FormatNextStart(MUEventSchedule const& sched, MUEventRuntimeState const* st)
    {
        if (!st || st->nextStartUnix == 0)
            return "unscheduled";
        return FormatMUEventTime12h(st->nextStartUnix);
    }

    char const* StateName(MUEventState state)
    {
        switch (state)
        {
            case MUEventState::Registering: return "Registering";
            case MUEventState::Active:      return "Active";
            case MUEventState::Ended:       return "Ended (cooldown)";
            default:                        return "Idle";
        }
    }
}

class mu_event_commandscript : public CommandScript
{
public:
    mu_event_commandscript() : CommandScript("mu_event_commandscript") { }

    Acore::ChatCommands::ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable muEventSubTable =
        {
            { "list",       HandleMuEventList,       SEC_GAMEMASTER, Console::No },
            { "settime",    HandleMuEventSetTime,     SEC_ADMINISTRATOR, Console::No },
            { "setinterval",HandleMuEventSetInterval, SEC_ADMINISTRATOR, Console::No },
            { "forcestart", HandleMuEventForceStart,  SEC_GAMEMASTER, Console::No },
            { "forceend",   HandleMuEventForceEnd,    SEC_GAMEMASTER, Console::No },
            { "toggle",     HandleMuEventToggle,      SEC_ADMINISTRATOR, Console::No },
            { "reglead",    HandleMuEventSetRegLead,  SEC_ADMINISTRATOR, Console::No },
            { "duration",   HandleMuEventSetDuration, SEC_ADMINISTRATOR, Console::No },
            { "reload",     HandleMuEventReload,      SEC_ADMINISTRATOR, Console::No },
        };
        static ChatCommandTable commandTable =
        {
            { "muevent", muEventSubTable },
        };
        return commandTable;
    }

    static bool HandleMuEventList(ChatHandler* handler, char const* /*args*/)
    {
        auto const& schedules = GetAllMUEventSchedules();
        if (schedules.empty())
        {
            handler->PSendSysMessage("No event schedules loaded.");
            return true;
        }

        for (auto const& sched : schedules)
        {
            MUEventRuntimeState const* st = GetMUEventRuntimeState(sched.eventKey);
            handler->PSendSysMessage("|cffFFD700{}|r ({}) - {} - Next: {} - {}",
                sched.displayName.c_str(), sched.eventKey.c_str(),
                sched.enabled ? "|cff00FF00ON|r" : "|cffFF0000OFF|r",
                FormatNextStart(sched, st).c_str(),
                StateName(st ? st->state : MUEventState::Idle));
        }
        return true;
    }

    static bool HandleMuEventSetTime(ChatHandler* handler, std::string eventKey, std::string timesCsv)
    {
        std::string error;
        if (!MUEvent_SetFixedTimes(eventKey, timesCsv, error))
        {
            handler->PSendSysMessage("|cffFF0000Error:|r {}", error.c_str());
            return true;
        }
        handler->PSendSysMessage("|cff00FF00{} times updated.|r", eventKey.c_str());
        return true;
    }

    static bool HandleMuEventSetInterval(ChatHandler* handler, std::string eventKey, uint32 intervalSeconds, Optional<uint32> anchorSec)
    {
        std::string error;
        if (!MUEvent_SetInterval(eventKey, intervalSeconds, anchorSec.value_or(0), error))
        {
            handler->PSendSysMessage("|cffFF0000Error:|r {}", error.c_str());
            return true;
        }
        handler->PSendSysMessage("|cff00FF00{} interval updated.|r", eventKey.c_str());
        return true;
    }

    static bool HandleMuEventForceStart(ChatHandler* handler, std::string eventKey)
    {
        std::string error;
        if (!MUEvent_ForceStart(eventKey, error))
        {
            handler->PSendSysMessage("|cffFF0000Error:|r {}", error.c_str());
            return true;
        }
        handler->PSendSysMessage("|cff00FF00{} force-started.|r", eventKey.c_str());
        return true;
    }

    static bool HandleMuEventForceEnd(ChatHandler* handler, std::string eventKey)
    {
        std::string error;
        if (!MUEvent_ForceEnd(eventKey, error))
        {
            handler->PSendSysMessage("|cffFF0000Error:|r {}", error.c_str());
            return true;
        }
        handler->PSendSysMessage("|cff00FF00{} force-ended.|r", eventKey.c_str());
        return true;
    }

    static bool HandleMuEventToggle(ChatHandler* handler, std::string eventKey, std::string onOff)
    {
        bool enabled = (onOff == "on" || onOff == "1" || onOff == "true");
        std::string error;
        if (!MUEvent_Toggle(eventKey, enabled, error))
        {
            handler->PSendSysMessage("|cffFF0000Error:|r {}", error.c_str());
            return true;
        }
        handler->PSendSysMessage("|cff00FF00{} {}.|r", eventKey.c_str(), enabled ? "enabled" : "disabled");
        return true;
    }

    static bool HandleMuEventSetRegLead(ChatHandler* handler, std::string eventKey, uint32 seconds)
    {
        std::string error;
        if (!MUEvent_SetRegistrationLead(eventKey, seconds, error))
        {
            handler->PSendSysMessage("|cffFF0000Error:|r {}", error.c_str());
            return true;
        }
        handler->PSendSysMessage("|cff00FF00{} registration lead set to {} sec.|r", eventKey.c_str(), seconds);
        return true;
    }

    static bool HandleMuEventSetDuration(ChatHandler* handler, std::string eventKey, uint32 seconds)
    {
        std::string error;
        if (!MUEvent_SetDuration(eventKey, seconds, error))
        {
            handler->PSendSysMessage("|cffFF0000Error:|r {}", error.c_str());
            return true;
        }
        handler->PSendSysMessage("|cff00FF00{} duration set to {} sec.|r", eventKey.c_str(), seconds);
        return true;
    }

    static bool HandleMuEventReload(ChatHandler* handler, char const* /*args*/)
    {
        LoadMUEventSchedules();
        handler->PSendSysMessage("|cff00FF00Event schedules reloaded.|r");
        return true;
    }
};

void AddSC_mu_event_commandscript()
{
    new mu_event_commandscript();
}
