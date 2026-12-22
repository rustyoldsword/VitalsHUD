#pragma once

// Experience bar (1.5.0): the player's level progress as a long thin bar that fills live as XP arrives. Reads the
// game's own XP (PlayerSkills xp / levelThreshold), so it follows Experience (Nexus 17751), vanilla skill XP and any
// other mod that grants native XP.
// Defeat penalty: when Acheron defeats the player (its AcheronDefeated keyword appears on the player), a share of the
// level's XP is taken, never below the start of the level and never an earned level-up; at most once per cooldown.
namespace Vitals::Xp
{
	void RegisterCosave();  // plugin load: the co-save record (time of the last penalty)
	void Register();      // kPostPostLoad: the HUD element (SKSE Menu Framework)
	void Init();          // kDataLoaded: Acheron's keyword
	void Sample();        // main thread, with the meters (every 250 ms): publishes the XP, applies the defeat penalty
	void OnGameLoaded();  // kPostLoadGame / kNewGame
	std::string Describe();         // XP source for the menu
	std::string DescribePenalty();  // Acheron found? last penalty?
}
