#include "MobSpotMgr.h"

#include "Chat.h"
#include "CommandScript.h"
#include "Creature.h"
#include "MuCoreAddon.h"
#include "Player.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <string>

using namespace Acore::ChatCommands;

class MUMobSpotCommandScript : public CommandScript
{
public:
    MUMobSpotCommandScript() : CommandScript("MUMobSpotCommandScript") {}

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable muspotCommandTable =
        {
            { "create",  HandleCreate,  SEC_GAMEMASTER, Console::No },
            { "delete",  HandleDelete,  SEC_GAMEMASTER, Console::No },
            { "list",    HandleList,    SEC_GAMEMASTER, Console::No },
            { "mobs",    HandleMobs,    SEC_GAMEMASTER, Console::No },
            { "nearby",  HandleNearby,  SEC_GAMEMASTER, Console::No },
            { "preview", HandlePreview, SEC_GAMEMASTER, Console::No },
            { "target",  HandleTarget,  SEC_GAMEMASTER, Console::No },
            { "here",    HandleHere,    SEC_GAMEMASTER, Console::No },
            { "gps",     HandleGps,     SEC_GAMEMASTER, Console::No },
            { "reload",  HandleReload,  SEC_GAMEMASTER, Console::No },
        };

        static ChatCommandTable commandTable =
        {
            { "muspot", muspotCommandTable },
        };
        return commandTable;
    }

private:
    static bool ParseBaseArgs(char const* args, MUMobSpotCreateRequest& req, std::string& tail, ChatHandler* handler, std::string& error)
    {
        if (!args || !*args)
        {
            error = "Missing arguments.";
            return false;
        }

        char* buf = strtok((char*)args, " ");
        if (!buf)
        {
            error = "Missing creature entry.";
            return false;
        }

        req.creatureEntry = uint32(atoi(buf));

        if (!(buf = strtok(nullptr, " ")))
        {
            error = "Missing count.";
            return false;
        }
        req.count = uint8(std::max(1, atoi(buf)));

        if (!(buf = strtok(nullptr, " ")))
        {
            error = "Missing range.";
            return false;
        }
        req.range = float(atof(buf));

        if (!(buf = strtok(nullptr, " ")))
        {
            error = "Missing formation (random|circle|square).";
            return false;
        }
        if (!ParseMobSpotFormation(buf, req.formation))
        {
            error = "Invalid formation. Use random, circle, or square.";
            return false;
        }

        // Optional wander distance (5th token, numeric)
        req.wanderDistance = 5.f;
        req.creatureEntry2 = 0;
        tail.clear();
        if (char* rest = strtok(nullptr, ""))
        {
            // peek: if first token is numeric, it's wander distance
            char* space = strchr(rest, ' ');
            std::string firstTok = space ? std::string(rest, space - rest) : std::string(rest);
            char* end = nullptr;
            float w = strtof(firstTok.c_str(), &end);
            if (end != firstTok.c_str() && *end == '\0')
            {
                req.wanderDistance = w;
                rest = space ? space + 1 : nullptr;
            }

            // Optional e2 <entry2> token, followed by optional r2 <range2> w2 <wander2>
            if (rest && strncmp(rest, "e2 ", 3) == 0)
            {
                req.creatureEntry2 = uint32(atoi(rest + 3));
                char* afterE2 = strchr(rest + 3, ' ');
                rest = afterE2 ? afterE2 + 1 : nullptr;

                // r2 <range2>
                if (rest && strncmp(rest, "r2 ", 3) == 0)
                {
                    req.range2 = float(atof(rest + 3));
                    char* afterR2 = strchr(rest + 3, ' ');
                    rest = afterR2 ? afterR2 + 1 : nullptr;
                }

                // w2 <wander2>
                if (rest && strncmp(rest, "w2 ", 3) == 0)
                {
                    req.wanderDistance2 = float(atof(rest + 3));
                    char* afterW2 = strchr(rest + 3, ' ');
                    rest = afterW2 ? afterW2 + 1 : nullptr;
                }
            }

            tail = rest ? std::string(rest) : "";
        }

        Player* player = handler->GetSession()->GetPlayer();
        if (player)
        {
            req.phaseMask = player->GetPhaseMaskForSpawn();
            req.o = player->GetOrientation();
        }
        return true;
    }

    static bool ApplyHere(Player* player, MUMobSpotCreateRequest& req)
    {
        if (!player)
            return false;
        req.mapId = player->GetMapId();
        req.x = player->GetPositionX();
        req.y = player->GetPositionY();
        req.z = player->GetPositionZ();
        req.o = player->GetOrientation();
        req.resolveZ = false;
        return true;
    }

    static bool ApplyModeTail(std::string const& tail, MUMobSpotCreateRequest& req, ChatHandler* handler, std::string& error)
    {
        if (tail.empty())
            return ApplyHere(handler->GetSession()->GetPlayer(), req);

        if (tail.rfind("here", 0) == 0)
        {
            std::string name = tail.size() > 4 ? tail.substr(5) : "";
            if (!ApplyHere(handler->GetSession()->GetPlayer(), req))
            {
                error = "No player for here placement.";
                return false;
            }
            if (!name.empty())
                req.name = name;
            return true;
        }

        if (tail.rfind("zone", 0) == 0)
        {
            char nameBuf[256] = {};
            uint32 areaId = 0;
            float zx = 0.f;
            float zy = 0.f;
            int parsed = sscanf(tail.c_str(), "zone %u %f %f %255[^\n]", &areaId, &zx, &zy, nameBuf);
            if (parsed < 3)
            {
                error = "Usage: ... zone <areaId> <xPct> <yPct> [name]";
                return false;
            }

            uint32 mapId = 0;
            if (!ResolveMobSpotZoneCoords(areaId, zx, zy, mapId, error))
                return false;

            req.mapId = mapId;
            req.x = zx;
            req.y = zy;
            req.z = 0.f;
            req.resolveZ = true;
            if (parsed >= 4 && nameBuf[0])
                req.name = nameBuf;
            return true;
        }

        if (tail.rfind("map", 0) == 0)
        {
            char nameBuf[256] = {};
            uint32 mapId = 0;
            float mx = 0.f;
            float my = 0.f;
            float mz = 0.f;
            int parsed = sscanf(tail.c_str(), "map %u %f %f %f %255[^\n]", &mapId, &mx, &my, &mz, nameBuf);
            if (parsed < 3)
            {
                error = "Usage: ... map <mapId> <x> <y> [z] [name]";
                return false;
            }

            req.mapId = mapId;
            req.x = mx;
            req.y = my;
            req.resolveZ = parsed < 4;
            req.z = parsed >= 4 ? mz : 0.f;
            if (parsed >= 5 && nameBuf[0])
                req.name = nameBuf;
            else if (parsed == 4 && nameBuf[0] && strchr(nameBuf, '.') == nullptr && !isdigit(nameBuf[0]))
                req.name = nameBuf;
            return true;
        }

        error = "Placement must be: here | zone <areaId> <xPct> <yPct> | map <mapId> <x> <y> [z]";
        return false;
    }

    static bool HandleCreate(ChatHandler* handler, const char* args)
    {
        Player* player = handler->GetSession()->GetPlayer();
        if (!player)
            return true;

        MUMobSpotCreateRequest req;
        std::string tail;
        std::string error;
        if (!ParseBaseArgs(args, req, tail, handler, error))
        {
            handler->SendSysMessage("|cffFF0000[Spot]|r Usage: .muspot create <entry> <count> <range> <random|circle|square> here");
            handler->SendSysMessage("|cffFF0000[Spot]|r   .muspot create ... zone <areaId> <xPct> <yPct> [name]");
            handler->SendSysMessage("|cffFF0000[Spot]|r   .muspot create ... map <mapId> <x> <y> [z] [name]");
            handler->PSendSysMessage("|cffFF0000[Spot]|r {}", error);
            return true;
        }

        if (!ApplyModeTail(tail, req, handler, error))
        {
            handler->PSendSysMessage("|cffFF0000[Spot]|r {}", error);
            SendMobSpotError(player, error);
            return true;
        }

        uint32 spotId = 0;
        if (!CreateMUMobSpot(req, spotId, error))
        {
            handler->PSendSysMessage("|cffFF0000[Spot]|r {}", error);
            SendMobSpotError(player, error);
            return true;
        }

        handler->PSendSysMessage("|cff00FF00[Spot]|r Created spot {} ({} x {}) on map {}.",
            spotId, req.count, req.creatureEntry, req.mapId);
        SendMobSpotOk(player, spotId);
        return true;
    }

    static bool HandleDelete(ChatHandler* handler, const char* args)
    {
        Player* player = handler->GetSession()->GetPlayer();
        if (!args || !*args)
        {
            handler->SendSysMessage("Usage: .muspot delete <spotId>");
            return true;
        }

        uint32 spotId = uint32(atoi(args));
        std::string error;
        if (!DeleteMUMobSpot(spotId, error))
        {
            handler->PSendSysMessage("|cffFF0000[Spot]|r {}", error);
            if (player)
                SendMobSpotError(player, error);
            return true;
        }

        handler->PSendSysMessage("|cff00FF00[Spot]|r Deleted spot {}.", spotId);
        if (player)
            SendMUCoreAddonMessage(player, "SPOT_DEL:" + std::to_string(spotId));
        return true;
    }

    static bool HandleList(ChatHandler* handler, const char* args)
    {
        Player* player = handler->GetSession()->GetPlayer();
        if (!player)
            return true;

        uint32 mapFilter = 0;
        if (args && *args)
            mapFilter = uint32(atoi(args));

        SendMobSpotList(player, mapFilter);
        handler->SendSysMessage("|cffFFD700[Spot]|r Spot list sent to addon.");
        return true;
    }

    static bool HandleMobs(ChatHandler* handler, const char* args)
    {
        Player* player = handler->GetSession()->GetPlayer();
        if (!player)
            return true;

        uint32 mapId = player->GetMapId();
        if (args && *args)
            mapId = uint32(atoi(args));

        SendMobSpotMobsList(player, mapId);
        handler->PSendSysMessage("|cffFFD700[Spot]|r Mob list for map {} sent to addon.", mapId);
        return true;
    }

    static bool HandleNearby(ChatHandler* handler, const char* args)
    {
        Player* player = handler->GetSession()->GetPlayer();
        if (!player)
            return true;

        float range = 50.f;
        if (args && *args)
            range = std::max(5.f, float(atof(args)));

        SendMobSpotNearbyList(player, range);
        handler->PSendSysMessage("|cffFFD700[Spot]|r Nearby mobs ({}yd) sent to addon.", range);
        return true;
    }

    static bool HandlePreview(ChatHandler* handler, const char* args)
    {
        Player* player = handler->GetSession()->GetPlayer();
        if (!player)
            return true;

        MUMobSpotCreateRequest req;
        std::string tail;
        std::string error;
        if (!ParseBaseArgs(args, req, tail, handler, error))
        {
            handler->SendSysMessage("Usage: .muspot preview <entry> <count> <range> <formation> here|zone|map ...");
            return true;
        }

        if (!ApplyModeTail(tail, req, handler, error))
        {
            handler->PSendSysMessage("|cffFF0000[Spot]|r {}", error);
            return true;
        }

        if (!PreviewMUMobSpot(player, req, error))
        {
            handler->PSendSysMessage("|cffFF0000[Spot]|r {}", error);
            return true;
        }

        handler->SendSysMessage("|cff00FF00[Spot]|r Preview spawned (despawns in 60s).");
        return true;
    }

    static bool HandleTarget(ChatHandler* handler, const char* /*args*/)
    {
        Player* player = handler->GetSession()->GetPlayer();
        if (!player)
            return true;

        Creature* target = handler->getSelectedCreature();
        if (!target)
        {
            handler->SendSysMessage("|cffFF0000[Spot]|r Select a creature first.");
            return true;
        }

        SendMUCoreAddonMessage(player, "SPOT_TARGET:" + std::to_string(target->GetEntry()) + "|" +
            target->GetName() + "|" + std::to_string(target->GetLevel()));
        handler->PSendSysMessage("|cffFFD700[Spot]|r Target sent: {} ({})", target->GetName(), target->GetEntry());
        return true;
    }

    static bool HandleHere(ChatHandler* handler, const char* args)
    {
        Player* player = handler->GetSession()->GetPlayer();
        if (!player)
            return true;

        if (!args || !*args)
        {
            handler->SendSysMessage("Usage: .muspot here <entry> <count> <range> <random|circle|square> [wander] [e2 <entry2>] [name]");
            return true;
        }

        // Use a mutable copy so strtok can tokenize it
        char buf[512];
        strncpy(buf, args, sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';

        MUMobSpotCreateRequest req;
        req.wanderDistance = 5.f;
        req.creatureEntry2 = 0;

        char* tok = strtok(buf, " ");
        if (!tok) { handler->SendSysMessage("Usage: .muspot here <entry> <count> <range> <formation> [wander] [e2 <entry2>] [name]"); return true; }
        req.creatureEntry = uint32(atoi(tok));

        tok = strtok(nullptr, " ");
        if (!tok) { handler->SendSysMessage("Usage: .muspot here <entry> <count> <range> <formation> [wander] [e2 <entry2>] [name]"); return true; }
        req.count = uint8(std::max(1, atoi(tok)));

        tok = strtok(nullptr, " ");
        if (!tok) { handler->SendSysMessage("Usage: .muspot here <entry> <count> <range> <formation> [wander] [e2 <entry2>] [name]"); return true; }
        req.range = float(atof(tok));

        tok = strtok(nullptr, " ");
        if (!tok || !ParseMobSpotFormation(tok, req.formation))
        {
            handler->SendSysMessage("Usage: .muspot here <entry> <count> <range> <random|circle|square> [wander] [e2 <entry2>] [name]");
            return true;
        }

        // Remaining tokens: optional wander (numeric), optional e2 <entry2>, optional name
        std::string name;
        tok = strtok(nullptr, " ");
        while (tok)
        {
            // numeric → wander distance
            char* end = nullptr;
            float w = strtof(tok, &end);
            if (end != tok && *end == '\0')
            {
                req.wanderDistance = w;
                tok = strtok(nullptr, " ");
                continue;
            }

            // "e2" keyword → next token is entry2
            if (strcmp(tok, "e2") == 0)
            {
                tok = strtok(nullptr, " ");
                if (tok)
                    req.creatureEntry2 = uint32(atoi(tok));
                tok = strtok(nullptr, " ");
                continue;
            }

            // "r2" keyword → group2 range
            if (strcmp(tok, "r2") == 0)
            {
                tok = strtok(nullptr, " ");
                if (tok)
                    req.range2 = float(atof(tok));
                tok = strtok(nullptr, " ");
                continue;
            }

            // "w2" keyword → group2 wander
            if (strcmp(tok, "w2") == 0)
            {
                tok = strtok(nullptr, " ");
                if (tok)
                    req.wanderDistance2 = float(atof(tok));
                tok = strtok(nullptr, " ");
                continue;
            }

            // anything else → name (collect remaining)
            name = tok;
            tok = strtok(nullptr, "");
            if (tok)
                name += std::string(" ") + tok;
            break;
        }

        if (!name.empty())
            req.name = name;

        ApplyHere(player, req);

        uint32 spotId = 0;
        std::string error;
        if (!CreateMUMobSpot(req, spotId, error))
        {
            handler->PSendSysMessage("|cffFF0000[Spot]|r {}", error);
            SendMobSpotError(player, error);
            return true;
        }

        handler->PSendSysMessage("|cff00FF00[Spot]|r Created spot {} at your position.", spotId);
        SendMobSpotOk(player, spotId);
        return true;
    }

    static bool HandleReload(ChatHandler* handler, const char* /*args*/)
    {
        ReloadMUMobSpots();
        handler->SendSysMessage("|cff00FF00[Spot]|r Mob spots reloaded from database.");
        return true;
    }

    static bool HandleGps(ChatHandler* handler, const char* /*args*/)
    {
        Player* player = handler->GetSession()->GetPlayer();
        if (!player)
            return true;

        SendMobSpotGps(player);
        handler->PSendSysMessage("|cffFFD700[Spot]|r GPS sent: map {} ({:.1f}, {:.1f}) area {}.",
            player->GetMapId(), player->GetPositionX(), player->GetPositionY(), player->GetAreaId());
        return true;
    }
};

void AddSC_MUMobSpotCommands()
{
    new MUMobSpotCommandScript();
}
