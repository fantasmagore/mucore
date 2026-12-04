// CharonScript.cpp
// Charon NPC - gatekeeper for Devil's Square entry
// Also contains the Chaos Machine recipe for crafting Devil's Invitations.
//
// HOW TO INTEGRATE INTO mod_mucore.cpp:
//   1. Add  #include "DevilSquare.h"  near your other includes
//   2. Add  #include "CharonScript.h"  (or paste these classes inline)
//   3. In Addmod_mucoreScripts():
//        new CharonScript();
//   4. In your ChaosMachineScript::OnGossipHello add one menu item:
//        AddGossipItemFor(player, GOSSIP_ICON_INTERACT_1,
//            "Craft Devil's Invitation (Eye + Key + Chaos Jewel)",
//            GOSSIP_SENDER_MAIN, CM_ACTION_CRAFT_DS_INVITE);
//   5. In ChaosMachineScript::OnGossipSelect's switch add:
//        case CM_ACTION_CRAFT_DS_INVITE: CraftDevilsInvitation(player); break;
//   6. In Chaos Machine action range check:
//        if (action >= CM_ACTION_UPGRADE_BLESS && action <= CM_ACTION_CRAFT_DS_INVITE)
//            -- update the upper bound to include the new action

#include "DevilSquare.h"
#include "Chat.h"
#include "Creature.h"
#include "GossipDef.h"
#include "Item.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "ScriptedGossip.h"

// ============================================================================
// Charon NPC
// ============================================================================
class CharonScript : public CreatureScript
{
public:
    CharonScript() : CreatureScript("CharonScript") {}

    bool OnGossipHello(Player* player, Creature* creature) override
    {
        ClearGossipMenuFor(player);

        std::string reason;
        if (CanEnterDevilSquare(player, reason))
        {
            uint8 tier = 0;
            HasDevilsInvitation(player, tier);
            AddGossipItemFor(player, GOSSIP_ICON_BATTLE,
                "Enter Devil's Square (DS" + std::to_string(tier) + ") [Uses your Invitation]",
                GOSSIP_SENDER_MAIN, 1);
        }
        else
        {
            // Show why they can't enter as a menu item (read-only, action 0)
            AddGossipItemFor(player, GOSSIP_ICON_CHAT, reason, GOSSIP_SENDER_MAIN, 0);
        }

        AddGossipItemFor(player, GOSSIP_ICON_CHAT, "What is Devil's Square?", GOSSIP_SENDER_MAIN, 2);
        AddGossipItemFor(player, GOSSIP_ICON_CHAT, "How do I craft a Devil's Invitation?", GOSSIP_SENDER_MAIN, 3);

        SendGossipMenuFor(player, creature->GetEntry(), creature->GetGUID());
        return true;
    }

    bool OnGossipSelect(Player* player, Creature* creature, uint32 /*sender*/, uint32 action) override
    {
        ClearGossipMenuFor(player);

        switch (action)
        {
            case 0:
                // Non-interactive info item — just close
                CloseGossipMenuFor(player);
                break;

            case 1:
                // Enter Devil's Square
                CloseGossipMenuFor(player);
                EnterDevilSquare(player);
                break;

            case 2:
                AddGossipItemFor(player, GOSSIP_ICON_CHAT,
                    "Devil's Square is a timed arena event. Up to 20 players battle endless waves "
                    "of monsters for 20 minutes and 15 seconds. Earn points by killing monsters "
                    "and receive XP and gold rewards based on your final rank.",
                    GOSSIP_SENDER_MAIN, 0);
                AddGossipItemFor(player, GOSSIP_ICON_CHAT, "< Back", GOSSIP_SENDER_MAIN, 99);
                SendGossipMenuFor(player, creature->GetEntry(), creature->GetGUID());
                break;

            case 3:
                AddGossipItemFor(player, GOSSIP_ICON_CHAT,
                    "Collect a Devil's Eye and a Devil's Key (both drop from monsters of "
                    "appropriate level) then combine them with a Chaos Jewel at the Chaos Machine "
                    "to receive a Devil's Invitation. The tier of the Invitation matches the "
                    "tier of the Eye and Key you use.",
                    GOSSIP_SENDER_MAIN, 0);
                AddGossipItemFor(player, GOSSIP_ICON_CHAT, "< Back", GOSSIP_SENDER_MAIN, 99);
                SendGossipMenuFor(player, creature->GetEntry(), creature->GetGUID());
                break;

            case 99:
                OnGossipHello(player, creature);
                break;

            default:
                CloseGossipMenuFor(player);
                break;
        }

        return true;
    }
};

// ============================================================================
// Chaos Machine - Devil's Invitation crafting
// CraftDevilsInvitation() is implemented in DevilSquare.cpp
// Call it from ChaosMachineScript::OnGossipSelect:
//   case CM_ACTION_CRAFT_DS_INVITE: CloseGossipMenuFor(player); CraftDevilsInvitation(player); return true;

void AddSC_CharonScript()
{
    new CharonScript();
}
