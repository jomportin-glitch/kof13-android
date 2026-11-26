#pragma once

#include <cstdint>
#include <string>

namespace kof13::roguelike {

// Modal screens shown by Android CrimsonOverlay (or inspected by host UI).
enum ModalKind : int {
    kModalNone = 0,
    kModalStarter = 1,     // Pick 1 of 3 opening stances + optional Covenant pact
    kModalDraft = 2,       // Post-fight 1 of 3 Relic draft (plus Reroll / Salvage)
    kModalPath = 3,        // Choose next node on branching Act map (Clash/Elite/Tag/Shop/Sanctuary/Event/Boss)
    kModalShop = 4,        // Underground black market shop
    kModalSanctuary = 5,   // Rest / Upgrade Relic / Forge HP
    kModalEvent = 6,       // Random KOF XIII Anomaly encounter
    kModalVictory = 7,     // Stage 15 Evil Ash defeated (Bank Clear or Enter Endless Abyss)
    kModalGameOver = 8,    // Run summary + Soul Shards earned + Retry/Exit
    kModalHub = 9,         // Standalone pause/codex/meta-Altar/settings view (does not block Lua if outside run)
    kModalResume = 10,     // Prompt to resume a suspended run from disk or start fresh
};

// UI commands sent from Android UI -> C++ engine.
enum UiAction : int {
    kActToggleEnabled = 1,   // param1: 0/1 (roguelike mode on/off)
    kActToggleCovenant = 2,  // param1: bit index 0..3
    kActPickStarter = 3,     // param1: card index 0..2
    kActPickDraft = 4,       // param1: card index 0..3
    kActRerollDraft = 5,     // reroll draft choices (costs Coins or free reroll)
    kActSalvageDraft = 6,    // skip draft & salvage for bonus Coins
    kActPickPath = 7,        // param1: branch index 0..2
    kActBuyShop = 8,         // param1: shop slot 0..4
    kActLeaveShop = 9,       // exit shop -> go back to next path choice
    kActPickSanctuary = 10,  // param1: choice 0..2
    kActPickEvent = 11,      // param1: choice 0..2
    kActBossContinue = 12,   // param1: 0 = Bank Clear & End Run, 1 = Endless Abyss (Stage 16+)
    kActBuyMeta = 13,        // param1: meta upgrade id 0..7
    kActCloseModal = 14,     // close Hub/GameOver/etc.
    kActAbandonRun = 15,     // forfeit active run from Hub
    kActRerollShop = 16,     // refresh shop inventory for Coins
    kActSuspendRun = 17,     // save current run to disk & exit cleanly back to menu
    kActResumeChoice = 18,   // param1: 1 = Resume saved run, 0 = Start fresh run
};

struct HudSnapshot {
    bool enabled = true;
    bool active_run = false;
    bool in_battle = false;
    bool modal_open = false;
    int modal_kind = kModalNone;
    int act = 1;
    int stage = 0;
    int max_stage = 15;
    int coins = 0;
    int shards = 0;
    int p1_hp = 1000;
    int p1_max_hp = 1000;
    int p2_hp = 1000;
    int p2_max_hp = 1000;
    int p1_atk_pct = 100;
    int p1_def_pct = 100;
    int p1_crit_pct = 0;
    int p1_lifesteal_pct = 0;
    int burn_stacks = 0;
    int chill_frames = 0;
    int combo_hits = 0;
    int combo_dmg = 0;
    int enemy_mutator_mask = 0;
    int covenant_mask = 0;
    int relic_count = 0;
    bool second_wind_ready = false;
    bool second_wind_used = false;
    char p1_name[24] = {};
    char p2_name[24] = {};
    char node_title[40] = {};
    char enemy_tag[64] = {};
    char status_flash[48] = {};
    char relics_brief[128] = {};
};

// Install all NCE/recomp hooks onto main.bin (call from game::after_init()).
void install_hooks(uint64_t main_base);

// Persisted toggle (defaults to true so Survival -> Crimson Trial out of the box).
bool is_enabled();
void set_enabled(bool enabled);

// State queries used by platform UI / overlay / sidebar.
bool has_active_run();
bool is_modal_open();
int current_modal_kind();

// Open / close the standalone Crimson Hub (Meta Altar, Build Inspector, Records, Toggle).
void open_hub_modal();
void close_hub_modal();

// Full UI state serialized as JSON for CrimsonOverlay.java.
std::string get_ui_state_json();

// Process button/card selection from CrimsonOverlay.java. Returns true if state changed.
bool handle_ui_action(int action, int param1, int param2);

// Lightweight lock-free/quick HUD snapshot for 60Hz overlay strip & GameActivity polling.
void get_hud_ints(int out[16]);
HudSnapshot get_hud_snapshot();

// Register UI wake callback (arg: 1 = open modal / wake UI, 0 = hide modal).
using UiWakeCallback = void (*)(int what);
void set_ui_wake_cb(UiWakeCallback cb);

}  // namespace kof13::roguelike
