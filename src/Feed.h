#pragma once

// Messages in their own HUD panel instead of the vanilla notification waterfall. SexLab Survival Framework 0.6.0+
// routes SLS's Debug.Notification calls here once this panel claims them (SLSFW_ClaimMessages); other SKSE plugins
// push their lines straight here with the export VitalsHUD_PushMessage (1.4.0), with or without SL Survival.
namespace Vitals::Feed
{
	void        Init();      // kDataLoaded: the panel on when [Messages] bMessages is on; claims SLS's messages if present
	void        Register();  // the HUD element (after SKSE Menu Framework is up)
	bool        Push(const char* a_text);  // VitalsHUD_PushMessage: any thread; false = the panel is off
	bool        Claimed();
	std::string Describe();
}
