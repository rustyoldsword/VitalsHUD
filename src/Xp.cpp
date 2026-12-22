#include "Xp.h"

#include "Feed.h"
#include "Hud.h"
#include "Meters.h"
#include "Settings.h"
#include "Typo.h"

#pragma warning(push)
#pragma warning(disable : 4099 5054)
#include <SKSEMenuFramework.h>
#pragma warning(pop)

namespace Vitals::Xp
{
	namespace
	{
		using ImGuiMCP::ImU32;
		using ImGuiMCP::ImVec2;
		namespace DL = ImGuiMCP::ImDrawListManager;
		using Clock = std::chrono::steady_clock;

		// ---------------------------------------------------------------- main thread -> render thread

		struct Published
		{
			bool          valid{ false };
			std::uint32_t epoch{ 0 };  // changes on every game load: the bar snaps instead of animating
			std::uint16_t level{ 0 };
			float         xp{ 0.0f };
			float         threshold{ 0.0f };
		};

		std::mutex              g_lock;
		Published               g_published;
		std::atomic<std::uint32_t> g_epoch{ 0 };

		// ---------------------------------------------------------------- defeat penalty (main thread)

		RE::BGSKeyword*    g_defeated{ nullptr };  // Acheron.esm 000801 AcheronDefeated, on the defeated actor's base
		bool               g_wasDefeated{ false };
		Clock::time_point  g_settleUntil{};        // Acheron re-adds its keyword on load: no penalty right after one
		std::atomic<float> g_lastPenaltyHour{ -1.0f };  // game hours; -1 = never (co-saved)
		std::atomic<int>   g_lastLoss{ 0 };

		constexpr std::uint32_t kCosaveId = 'VHXP';
		constexpr std::uint32_t kRecordPenalty = 'PNLT';
		constexpr std::uint32_t kRecordVersion = 1;

		void OnSave(SKSE::SerializationInterface* a_intfc)
		{
			const float hour = g_lastPenaltyHour.load();
			if (a_intfc->OpenRecord(kRecordPenalty, kRecordVersion)) {
				a_intfc->WriteRecordData(hour);
			}
		}

		void OnLoad(SKSE::SerializationInterface* a_intfc)
		{
			std::uint32_t type = 0;
			std::uint32_t version = 0;
			std::uint32_t length = 0;
			while (a_intfc->GetNextRecordInfo(type, version, length)) {
				if (type == kRecordPenalty && version == kRecordVersion) {
					float hour = -1.0f;
					if (a_intfc->ReadRecordData(hour)) {
						g_lastPenaltyHour = hour;
					}
				}
			}
		}

		void OnRevert(SKSE::SerializationInterface*)
		{
			g_lastPenaltyHour = -1.0f;
			g_lastLoss = 0;
		}

		void Announce(const std::string& a_text)
		{
			if (!Feed::Push(a_text.c_str())) {
				RE::SendHUDMessage::ShowHUDMessage(a_text.c_str());
			}
		}

		// the player has just been defeated by Acheron
		void OnDefeat(RE::PlayerCharacter* a_player, RE::PlayerCharacter::PlayerSkills::Data* a_data)
		{
			const auto& s = Settings::Get();
			const float share = std::clamp(s.fDeathPenalty, 0.0f, 100.0f) / 100.0f;
			if (share <= 0.0f) {
				logger::info("xp: defeated by Acheron - penalty off");
				return;
			}
			auto*       calendar = RE::Calendar::GetSingleton();
			const float hours = calendar ? calendar->GetHoursPassed() : 0.0f;
			const float last = g_lastPenaltyHour.load();
			const float cooldown = std::max(0.0f, s.fPenaltyHours);
			if (last >= 0.0f && hours >= last && hours - last < cooldown) {
				logger::info("xp: defeated by Acheron - no penalty, the last one was {:.1f} game hours ago (cooldown {:.0f})", hours - last, cooldown);
				return;
			}
			// the level's start is the floor; an earned but not yet taken level-up is kept as well
			const float floor = a_data->xp >= a_data->levelThreshold ? a_data->levelThreshold : 0.0f;
			const float loss = std::min(std::max(0.0f, a_data->xp - floor), a_data->levelThreshold * share);
			g_lastPenaltyHour = hours;
			if (loss < 0.5f) {
				logger::info("xp: defeated by Acheron - nothing to take (level {}, {:.0f} / {:.0f} XP)", a_player->GetLevel(), a_data->xp, a_data->levelThreshold);
				return;
			}
			const float before = a_data->xp;
			a_data->xp -= loss;
			g_lastLoss = static_cast<int>(std::lround(loss));
			logger::info("xp: defeated by Acheron - lost {:.0f} XP ({:.0f}% of the level): {:.0f} -> {:.0f} / {:.0f}, level {}", loss, share * 100.0f, before, a_data->xp,
				a_data->levelThreshold, a_player->GetLevel());
			Announce(std::format("Defeated: you lost {} XP", g_lastLoss.load()));
		}

		// ---------------------------------------------------------------- the bar (render thread)

		struct Pop
		{
			int               amount;
			Clock::time_point at;
		};

		struct Anim
		{
			bool              init{ false };
			std::uint32_t     epoch{ 0 };
			std::uint16_t     level{ 0 };
			float             xp{ 0.0f };
			float             shown{ 0.0f };    // drawn fill 0..1, eases toward the real one
			int               wraps{ 0 };       // level-ups still to animate: fill to the end, flash, start over
			float             lossFrom{ 0.0f }; // red segment of the last penalty, fading
			float             lossTo{ 0.0f };
			Clock::time_point lossAt{};
			Clock::time_point flashAt{};
			Clock::time_point changedAt{};
			Clock::time_point frameAt{};
			float             alpha{ 0.0f };
			std::deque<Pop>   pops;
		};
		Anim g_anim;  // render thread only

		ImU32 Col(int a_r, int a_g, int a_b, float a_alpha)
		{
			return IM_COL32(a_r, a_g, a_b, static_cast<int>(std::clamp(a_alpha, 0.0f, 1.0f) * 255.0f));
		}

		float Seconds(Clock::time_point a_from, Clock::time_point a_to)
		{
			return std::chrono::duration<float>(a_to - a_from).count();
		}

		// follow the published XP: gains ease in, losses show a fading red piece, level-ups wrap around
		void Update(const Published& a_xp, Clock::time_point a_now, float a_dt)
		{
			auto&       a = g_anim;
			const float fill = a_xp.threshold > 0.0f ? std::clamp(a_xp.xp / a_xp.threshold, 0.0f, 1.0f) : 0.0f;
			if (!a.init || a.epoch != a_xp.epoch || a_xp.level < a.level) {
				a = Anim{};
				a.init = true;
				a.epoch = a_xp.epoch;
				a.level = a_xp.level;
				a.xp = a_xp.xp;
				a.shown = fill;
				a.frameAt = a_now;
				return;
			}
			if (a_xp.level > a.level) {
				a.wraps += a_xp.level - a.level;
				a.level = a_xp.level;
				a.xp = a_xp.xp;
				a.changedAt = a_now;
			} else if (const float delta = a_xp.xp - a.xp; std::abs(delta) >= 0.5f) {
				if (delta > 0.0f) {
					a.pops.push_back({ static_cast<int>(std::lround(delta)), a_now });
				} else {
					const float from = std::max(a.shown, a_xp.threshold > 0.0f ? std::clamp(a.xp / a_xp.threshold, 0.0f, 1.0f) : 0.0f);
					a.lossFrom = from;
					a.lossTo = fill;
					a.lossAt = a_now;
					a.shown = std::min(a.shown, fill);
					a.pops.push_back({ static_cast<int>(std::lround(delta)), a_now });
				}
				a.xp = a_xp.xp;
				a.changedAt = a_now;
			}
			while (a.pops.size() > 4) {
				a.pops.pop_front();
			}

			if (a.wraps > 0) {
				a.shown = std::min(1.0f, a.shown + a_dt * 1.6f);
				if (a.shown >= 1.0f) {
					a.shown = 0.0f;
					--a.wraps;
					a.flashAt = a_now;
				}
			} else if (a.shown < fill) {
				// quick at first, gentle at the end, always arrives
				a.shown = std::min(fill, a.shown + (fill - a.shown) * std::min(1.0f, a_dt * 3.0f) + a_dt * 0.02f);
			} else {
				a.shown = fill;
			}
		}

		bool Busy(const Anim& a_anim, Clock::time_point a_now)
		{
			return a_anim.wraps > 0 || Seconds(a_anim.flashAt, a_now) < 1.2f || Seconds(a_anim.lossAt, a_now) < 1.5f || !a_anim.pops.empty();
		}

		void __stdcall Draw()
		{
			const auto& s = Settings::Get();
			auto*       io = ImGuiMCP::GetIO();
			auto*       ui = RE::UI::GetSingleton();
			if (!io || !ui || s.iXpBar == 2) {
				return;
			}
			const auto now = Clock::now();
			auto&      a = g_anim;
			const float dt = a.frameAt == Clock::time_point{} ? 0.0f : std::clamp(Seconds(a.frameAt, now), 0.0f, 0.1f);
			a.frameAt = now;

			Published xp;
			{
				std::scoped_lock lock(g_lock);
				xp = g_published;
			}
			Context context;
			(void)Meters::Read(context);
			const bool preview = Hud::MenuOpen() && Hud::PreviewEnabled();
			if (!preview && (!context.ready || !xp.valid)) {
				a.alpha = 0.0f;
				return;
			}
			if (xp.valid) {
				Update(xp, now, dt);
			} else {
				xp = { true, 0, 12, 180.0f, 375.0f };  // preview in the main menu: sample values
			}
			std::erase_if(a.pops, [&](const Pop& p) { return Seconds(p.at, now) > 2.4f; });

			const bool pending = xp.threshold > 0.0f && xp.xp >= xp.threshold;  // a level-up is waiting in the skills menu
			bool       wanted = s.iXpBar == 1 || pending || Busy(a, now) || Seconds(a.changedAt, now) < std::max(1.0f, s.fXpLinger);
			wanted = wanted && !context.menu && ui->IsShowingMenus() && !(s.bHideInCombat && context.combat) && !(s.bHideInScenes && context.scene) &&
			         !(s.bHideInDialogue && context.dialogue);
			if (preview) {
				wanted = true;
				a.alpha = 1.0f;
			}
			a.alpha = std::clamp(a.alpha + (wanted ? dt * 4.0f : -dt * 2.0f), 0.0f, 1.0f);
			if (a.alpha <= 0.0f) {
				return;
			}

			const float k = std::clamp(s.fXpScale, 0.4f, 3.0f) * (io->DisplaySize.y / 1080.0f);
			const float width = std::clamp(s.fXpWidth, 150.0f, 1600.0f) * k;
			const float barH = 7.0f * k;
			const float text = 14.0f * k;
			const float gap = 3.0f * k;
			const float top = s.bXpText ? text + gap : 0.0f;
			const float height = top + barH;
			float       x = std::clamp(s.fXpPosX, 0.0f, 1.0f) * io->DisplaySize.x - width * 0.5f;  // the position is the bar's centre
			float       y = std::clamp(s.fXpPosY, 0.0f, 1.0f) * io->DisplaySize.y;

			// in preview the bar is dragged like the panel
			static bool   dragging = false;
			static ImVec2 grab{};
			if (preview) {
				const bool inside = io->MousePos.x >= x && io->MousePos.x <= x + width && io->MousePos.y >= y - 4.0f * k && io->MousePos.y <= y + height + 4.0f * k;
				if (!dragging && io->MouseDown[0] && inside && !ImGuiMCP::IsWindowHovered(ImGuiMCP::ImGuiHoveredFlags_AnyWindow)) {
					dragging = true;
					grab = { io->MousePos.x - (x + width * 0.5f), io->MousePos.y - y };
				}
				if (dragging) {
					if (io->MouseDown[0]) {
						auto& edit = Settings::Get();
						edit.fXpPosX = std::clamp((io->MousePos.x - grab.x) / io->DisplaySize.x, 0.0f, 1.0f);
						edit.fXpPosY = std::clamp((io->MousePos.y - grab.y) / io->DisplaySize.y, 0.0f, 1.0f);
					} else {
						dragging = false;
						Settings::Save();
					}
				}
			} else {
				dragging = false;
			}

			const float o = std::clamp(s.fOpacity, 0.1f, 1.0f) * a.alpha;
			auto*       list = ImGuiMCP::GetBackgroundDrawList();  // under every ImGui window, so the SMF menu covers it
			auto*       font = Typo::Font();
			const float by = y + top;
			const float r = barH * 0.5f;
			const auto  all = ImGuiMCP::ImDrawFlags_RoundCornersAll;

			if (preview) {
				DL::AddRect(list, { x - 4.0f * k, y - 4.0f * k }, { x + width + 4.0f * k, y + height + 4.0f * k }, Col(255, 255, 255, dragging ? 0.7f : 0.3f), 4.0f * k, all,
					std::max(1.0f, k));
			}

			// track, then the filled part (gold, brighter on top), the part still filling in, the red piece of a penalty
			DL::AddRectFilled(list, { x, by }, { x + width, by + barH }, Col(8, 10, 16, 0.62f * o), r, all);
			const float fill = xp.threshold > 0.0f ? std::clamp(xp.xp / xp.threshold, 0.0f, 1.0f) : 0.0f;
			const float shown = xp.valid && a.init ? a.shown : fill;
			static const auto start = now;
			const float       pulse = 0.5f + 0.5f * std::sin(Seconds(start, now) * 4.0f);
			if (a.wraps == 0 && fill > shown + 0.001f) {
				DL::AddRectFilled(list, { x, by }, { x + width * fill, by + barH }, Col(255, 244, 196, (0.45f + 0.35f * pulse) * o), r, all);
			}
			if (shown > 0.001f) {
				const float w = std::max(barH, width * shown);
				DL::AddRectFilled(list, { x, by }, { x + w, by + barH }, Col(214, 162, 58, 0.95f * o), r, all);
				DL::AddRectFilled(list, { x + r * 0.5f, by + 1.0f * k }, { x + w - r * 0.5f, by + barH * 0.45f }, Col(255, 226, 140, 0.55f * o), r * 0.5f, all);
			}
			if (const float age = Seconds(a.lossAt, now); age < 1.5f && a.lossFrom > a.lossTo) {
				DL::AddRectFilled(list, { x + width * a.lossTo, by }, { x + width * a.lossFrom, by + barH }, Col(214, 52, 40, (1.0f - age / 1.5f) * 0.9f * o), r, all);
			}
			// ten segments, like the vanilla skill bars
			for (int i = 1; i < 10; ++i) {
				const float tx = x + width * static_cast<float>(i) / 10.0f;
				DL::AddLine(list, { tx, by + 1.0f * k }, { tx, by + barH - 1.0f * k }, Col(0, 0, 0, 0.45f * o), std::max(1.0f, k));
			}
			const float flash = std::max(0.0f, 1.0f - Seconds(a.flashAt, now) / 1.2f);
			const float glow = std::max(flash, pending ? 0.35f + 0.45f * pulse : 0.0f);
			DL::AddRect(list, { x, by }, { x + width, by + barH }, glow > 0.0f ? Col(255, 228, 150, glow * o) : Col(0, 0, 0, 0.6f * o), r, all, std::max(1.0f, k) * (glow > 0.0f ? 1.6f : 1.0f));

			if (s.bXpText) {
				const auto left = std::format("Level {}", xp.level);
				Typo::Draw(list, font, text, { x + 2.0f * k, y }, Col(236, 238, 242, o), left.c_str(), 0.0f, 0.7f * o);
				const auto right = pending ? std::string{ "Level up!" } : std::format("{:.0f} / {:.0f} XP", std::floor(xp.xp), xp.threshold);
				const auto size = ImGuiMCP::ImFontManger::CalcTextSizeA(font, text, FLT_MAX, 0.0f, right.c_str(), nullptr, nullptr);
				Typo::Draw(list, font, text, { x + width - size.x - 2.0f * k, y }, pending ? Col(255, 226, 140, (0.7f + 0.3f * pulse) * o) : Col(236, 238, 242, 0.85f * o),
					right.c_str(), 0.0f, 0.7f * o);
			}

			// "+50 XP" rises from the end of the fill and fades; losses in red
			float stack = 0.0f;
			for (auto it = a.pops.rbegin(); it != a.pops.rend(); ++it) {
				const float age = Seconds(it->at, now);
				const float pa = std::min(std::clamp(age / 0.15f, 0.0f, 1.0f), std::clamp((2.4f - age) / 0.8f, 0.0f, 1.0f)) * o;
				const auto  label = std::format("{:+d} XP", it->amount);
				const float size = text * 1.1f;
				const auto  extent = ImGuiMCP::ImFontManger::CalcTextSizeA(font, size, FLT_MAX, 0.0f, label.c_str(), nullptr, nullptr);
				const float px = std::clamp(x + width * fill - extent.x * 0.5f, x, x + width - extent.x);
				const float py = by - extent.y - 6.0f * k - age * 14.0f * k - stack;
				Typo::Draw(list, font, size, { px, py }, it->amount > 0 ? Col(255, 226, 140, pa) : Col(255, 110, 90, pa), label.c_str(), 0.0f, 0.7f * pa);
				stack += extent.y * 0.8f;
			}
		}
	}

	void RegisterCosave()
	{
		if (auto* serialization = SKSE::GetSerializationInterface()) {
			serialization->SetUniqueID(kCosaveId);
			serialization->SetSaveCallback(OnSave);
			serialization->SetLoadCallback(OnLoad);
			serialization->SetRevertCallback(OnRevert);
		}
	}

	void Register()
	{
		if (!SKSEMenuFramework::IsInstalled()) {
			return;
		}
		static auto* element = SKSEMenuFramework::AddHudElement(Draw);
		(void)element;
	}

	void Init()
	{
		if (auto* data = RE::TESDataHandler::GetSingleton()) {
			g_defeated = data->LookupForm<RE::BGSKeyword>(0x000801, "Acheron.esm"sv);
		}
		logger::info("xp: bar {}; defeat penalty: {}", Settings::Get().iXpBar == 2 ? "off" : "on", DescribePenalty());
	}

	void Sample()
	{
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* skills = player ? player->GetInfoRuntimeData().skills : nullptr;
		auto* data = skills ? skills->data : nullptr;
		if (!data) {
			return;
		}

		if (g_defeated) {
			const bool defeated = player->HasKeyword(g_defeated);
			if (Clock::now() >= g_settleUntil && defeated && !g_wasDefeated) {
				OnDefeat(player, data);
			}
			g_wasDefeated = defeated;
		}

		std::scoped_lock lock(g_lock);
		g_published = { data->levelThreshold > 0.0f, g_epoch.load(), player->GetLevel(), data->xp, data->levelThreshold };
	}

	void OnGameLoaded()
	{
		++g_epoch;
		g_settleUntil = Clock::now() + 5s;
		g_wasDefeated = false;
	}

	std::string Describe()
	{
		std::scoped_lock lock(g_lock);
		if (!g_published.valid) {
			return "no game loaded";
		}
		return std::format("level {}, {:.0f} / {:.0f} XP (the game's own XP: Experience, skills or any mod)", g_published.level, g_published.xp, g_published.threshold);
	}

	std::string DescribePenalty()
	{
		if (!g_defeated) {
			return "Acheron.esm not found - no penalty";
		}
		const float pct = std::clamp(Settings::Get().fDeathPenalty, 0.0f, 100.0f);
		if (pct <= 0.0f) {
			return "Acheron found, penalty off";
		}
		auto        text = std::format("Acheron found, {:.0f}% of the level per defeat", pct);
		const float last = g_lastPenaltyHour.load();
		if (auto* calendar = RE::Calendar::GetSingleton(); calendar && last >= 0.0f) {
			text += std::format("; last {:.1f} game hours ago (-{} XP)", std::max(0.0f, calendar->GetHoursPassed() - last), g_lastLoss.load());
		}
		return text;
	}
}
