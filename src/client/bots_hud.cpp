// SPDX-License-Identifier: MIT
// Copyright (c) 2026 BlockyOS contributors

#include "bots.h"
#include "workstation.h"
#include "wood.h"
#include "client/renderingengine.h"
#include "fontengine.h"
#include "gui/mainmenumanager.h"
#include "settings.h"
#include <IGUIFont.h>
#include <IVideoDriver.h>
#include <json/json.h>
#include <algorithm>
#include <cmath>

namespace {
constexpr size_t LEVEL_BARS = 28;
constexpr float NOTE_SECONDS = 7, FADE = 0.35f;
const video::SColor CREAM(255, 255, 245, 215), GOLD(255, 247, 195, 109), MINT(255, 191, 234, 142);
const video::SColor WOOD(255, 54, 32, 23), INK(255, 25, 50, 41), RED(255, 232, 92, 74);

float secondsSince(std::chrono::steady_clock::time_point then)
{
	return std::chrono::duration<float>(std::chrono::steady_clock::now() - then).count();
}

video::SColor faded(video::SColor color, float alpha)
{
	color.setAlpha(std::clamp<int>(color.getAlpha() * alpha, 0, 255));
	return color;
}

// Sizes in points, drawn in the display's own pixels.
struct Pen {
	video::IVideoDriver *driver;
	float scale = RenderingEngine::getDisplayDensity();
	int width = driver->getScreenSize().Width, height = driver->getScreenSize().Height;

	int px(float points) const { return std::lround(points * scale); }
	int edge() const { return std::max(1, px(1)); }

	struct Font {
		gui::IGUIFont *face;
		int line;
		int measure(const std::wstring &text) const { return face->getDimension(text.c_str()).Width; }
	};
	Font font(int size, bool bold = false) const
	{
		FontSpec spec(size, FM_Standard, bold, false);
		spec.allow_server_media = false; // A world must not restyle these.
		return {g_fontengine->getFont(spec), int(g_fontengine->getTextHeight(spec) * 1.25f)};
	}
	void write(const Font &font, const std::wstring &text, int x, int y, video::SColor color) const
	{
		font.face->draw(text.c_str(), {x, y, x + font.measure(text) + 1, y + font.line}, color, false, true);
	}
};

std::wstring oneLine(const std::string &text, size_t limit)
{
	return utf8_to_wide(caption(text, limit));
}

// Break text into lines. Keep the first or the last few of them.
std::vector<std::wstring> wrap(const Pen::Font &font, const std::wstring &text, int width,
		size_t most, bool keep_end = false)
{
	std::vector<std::wstring> lines(1);
	std::wstring word;
	const auto place = [&] {
		auto &line = lines.back();
		const auto joined = line.empty() ? word : line + L" " + word;
		if (font.measure(joined) <= width) {
			line = joined;
		} else {
			if (!line.empty())
				lines.emplace_back();
			// A word wider than the box continues on the next line.
			while (font.measure(word) > width && word.size() > 1) {
				size_t fit = word.size() - 1;
				while (fit > 1 && font.measure(word.substr(0, fit)) > width)
					--fit;
				lines.back() = word.substr(0, fit);
				lines.emplace_back();
				word.erase(0, fit);
			}
			lines.back() = word;
		}
		word.clear();
	};
	for (wchar_t c : text) {
		if (c > 32 && c != 127)
			word += c;
		else if (!word.empty())
			place();
	}
	if (!word.empty())
		place();
	if (lines.size() > most) {
		if (keep_end) {
			lines.erase(lines.begin(), lines.end() - most);
			lines.front() = L"... " + lines.front();
		} else {
			lines.resize(most);
			lines.back() += L"...";
		}
		// Make room for the dots.
		auto &cut = keep_end ? lines.front() : lines.back();
		while (cut.size() > 5 && font.measure(cut) > width)
			cut.erase(keep_end ? 4 : cut.size() - 4, 1);
	}
	return lines;
}

// The top of the hotbar, which these stay clear of. Mirrors Hud::drawHotbar.
int aboveHotbar(const Pen &pen)
{
	const float hud = g_settings->getFloat("hud_scaling", 0.5f, 20.0f);
	return pen.height - pen.px(48 * hud * 14 / 12 + 4 * hud + 14);
}
}

bool Bots::setHud(const Json::Value &msg)
{
	const auto text = [](const Json::Value &v) {
		return v.isString() ? v.asString() : std::string();
	};
	for (const char *list : {"needs", "notes"}) {
		if (!msg[list].isNull() && !msg[list].isArray())
			return false;
		for (const auto &item : msg[list])
			if (!item.isObject())
				return false;
	}
	const auto &v = msg["voice"];
	if (!v.isNull() && !v.isObject())
		return false;

	needs.clear();
	for (const auto &item : msg["needs"])
		needs.push_back({text(item["name"]), text(item["text"])});

	notes.clear();
	std::map<std::string, Clock::time_point> still;
	for (const auto &item : msg["notes"]) {
		notes.push_back({item["id"].isString() ? item["id"].asString() : compact(item["id"]),
				text(item["name"]), text(item["text"])});
		const auto &id = notes.back().id;
		const auto seen = note_shown.find(id);
		still[id] = seen == note_shown.end() ? Clock::now() : seen->second;
	}
	note_shown = std::move(still);

	const auto was = voice.state;
	voice.state = v["state"] == "listening" ? Voice::State::Listening :
			v["state"] == "transcribing" ? Voice::State::Transcribing : Voice::State::Off;
	voice.name = text(v["name"]);
	voice.text = text(v["text"]);
	voice.level = v["level"].isNumeric() ? std::clamp(v["level"].asFloat(), 0.0f, 1.0f) : 0;
	if (voice.state == Voice::State::Listening && was != voice.state) {
		levels.assign(LEVEL_BARS, 0);
		level = 0;
		level_time = Clock::now();
	}
	return true;
}

std::string Bots::nameOf(u32 surface) const
{
	const auto name = names.find(surface);
	return name == names.end() ? "" : name->second;
}

void Bots::draw()
{
	if (isMenuActive())
		return;
	if (shown)
		drawPanel();
	drawNotes();
	if (shown)
		return; // The panel shows its own dictation.
	if (voice.state != Voice::State::Off)
		drawVoice();
	else if (!needs.empty())
		drawNeeds();
}

void Bots::drawPanel()
{
	const Pen pen{session.driver};
	auto *driver = session.driver;
	driver->draw2DRectangle({110, 13, 24, 21}, {0, 0, pen.width, pen.height});
	const int rim = 7 * pen.edge();
	panel(driver, {place.UpperLeftCorner - v2s32(rim, rim), place.LowerRightCorner + v2s32(rim, rim)},
			INK, pen.edge());
	const auto found = panels.find(shown);
	if (found != panels.end() && found->second.texture) {
		const auto size = found->second.texture->getSize();
		// Only a new window size makes these differ, until the host catches up.
		driver->draw2DImage(found->second.texture, place, {0, 0, (s32)size.Width, (s32)size.Height});
		return;
	}
	const auto name = nameOf(shown);
	const auto font = pen.font(18);
	const auto text = oneLine(name.empty() ? "Opening..." : "Opening " + name + "...", 60);
	font.face->draw(text.c_str(), place, CREAM, true, true);
}

void Bots::drawNotes()
{
	const Pen pen{session.driver};
	const auto title = pen.font(16, true), body = pen.font(15);
	const int pad = pen.px(14), wide = pen.px(320);
	int y = pen.px(16), drawn = 0;
	for (auto note = notes.rbegin(); note != notes.rend() && drawn < 3; ++note) {
		const float age = secondsSince(note_shown[note->id]);
		if (age >= NOTE_SECONDS)
			continue;
		++drawn;
		const float alpha = std::min({1.0f, age / FADE, (NOTE_SECONDS - age) / FADE});
		const auto lines = wrap(body, utf8_to_wide(note->text), wide - 2 * pad, 2);
		const int tall = 2 * pad + title.line + int(lines.size()) * body.line;
		const int x = pen.width - wide - pen.px(16);
		panel(session.driver, {x, y, x + wide, y + tall}, faded(WOOD, alpha), pen.edge());
		pen.write(title, oneLine(note->name, 30), x + pad, y + pad, faded(GOLD, alpha));
		for (size_t i = 0; i < lines.size(); ++i)
			pen.write(body, lines[i], x + pad, y + pad + title.line + int(i) * body.line, faded(CREAM, alpha));
		y += tall + pen.px(8);
	}
}

void Bots::drawNeeds()
{
	const Pen pen{session.driver};
	const auto title = pen.font(18, true), body = pen.font(15);
	const auto key = utf8_to_wide(Workstation::binding("keymap_blockyos_next"));
	const auto &need = needs.front();
	const auto go = L"Go to " + oneLine(need.name, 24);
	const auto more = needs.size() > 1 ? L"+" + std::to_wstring(needs.size() - 1) + L" more" : L"";
	const int pad = pen.px(14), gap = pen.px(12);
	const int cap = std::max(title.measure(key) + pen.px(20), title.line + body.line);
	const int text_wide = std::min(pen.px(420), pen.width - cap - 2 * pad - gap - pen.px(40));
	const auto why = wrap(body, utf8_to_wide(need.text), text_wide, 1).front();
	const int head = title.measure(go) + (more.empty() ? 0 : gap + body.measure(more));
	const int inner = std::max(head, body.measure(why));
	const int tall = 2 * pad + title.line + (why.empty() ? 0 : body.line);
	const int wide = 2 * pad + cap + gap + inner;
	const int x = (pen.width - wide) / 2, y = aboveHotbar(pen) - tall;
	panel(session.driver, {x, y, x + wide, y + tall}, WOOD, pen.edge());
	// The key, raised like a button.
	const core::rect<s32> face(x + pad, y + pad, x + pad + cap, y + tall - pad);
	session.driver->draw2DRectangle({255, 34, 19, 17}, face);
	session.driver->draw2DRectangle({255, 202, 228, 145},
			{face.UpperLeftCorner, face.LowerRightCorner - v2s32(0, pen.px(3))});
	session.driver->draw2DRectangle({255, 79, 115, 53},
			{face.UpperLeftCorner + v2s32(pen.edge() * 2, pen.edge() * 2),
			face.LowerRightCorner - v2s32(pen.edge() * 2, pen.px(5))});
	title.face->draw(key.c_str(), {face.UpperLeftCorner, face.LowerRightCorner - v2s32(0, pen.px(3))},
			CREAM, true, true);
	const int left = face.LowerRightCorner.X + gap;
	pen.write(title, go, left, y + pad, CREAM);
	if (!more.empty())
		pen.write(body, more, left + title.measure(go) + gap, y + pad + (title.line - body.line) / 2, MINT);
	pen.write(body, why, left, y + pad + title.line, GOLD);
}

void Bots::drawVoice()
{
	const Pen pen{session.driver};
	const auto title = pen.font(18, true), body = pen.font(16), small = pen.font(14);
	const bool listening = voice.state == Voice::State::Listening;
	const int pad = pen.px(16);
	const int wide = std::min(pen.px(520), pen.width - pen.px(40));
	std::vector<std::wstring> lines;
	if (!voice.text.empty()) {
		// Only the end of a long dictation fits.
		auto text = utf8_to_wide(voice.text);
		if (text.size() > 600)
			text.erase(0, text.size() - 600);
		lines = wrap(body, text, wide - 2 * pad, 3, true);
	}
	const int tall = 2 * pad + title.line + int(lines.size()) * body.line +
			(lines.empty() ? 0 : pen.px(6)) + (talking ? small.line + pen.px(4) : 0);
	const int x = (pen.width - wide) / 2, y = aboveHotbar(pen) - tall;
	panel(session.driver, {x, y, x + wide, y + tall}, INK, pen.edge());

	// A red light that breathes means the microphone is on.
	const float now = std::chrono::duration<float>(Clock::now().time_since_epoch()).count();
	const int dot = pen.px(12), dot_y = y + pad + (title.line - dot) / 2;
	const float glow = listening ? 0.8f + 0.2f * std::sin(now * 4) : 1;
	session.driver->draw2DRectangle({255, 13, 24, 21},
			{x + pad - pen.edge(), dot_y - pen.edge(), x + pad + dot + pen.edge(), dot_y + dot + pen.edge()});
	session.driver->draw2DRectangle(faded(listening ? RED : GOLD, glow),
			{x + pad, dot_y, x + pad + dot, dot_y + dot});
	const auto name = oneLine(voice.name, 24);
	std::wstring label = listening ? L"Listening" : L"Writing it down";
	if (!name.empty())
		label = (listening ? L"Talking to " : L"Writing to ") + name;
	if (!listening)
		label += std::wstring(1 + int(now * 3) % 3, L'.');
	pen.write(title, label, x + pad + dot + pen.px(10), y + pad, CREAM);

	if (listening) {
		// Sample at a fixed rate, so the meter moves the same on every display.
		constexpr auto tick = std::chrono::milliseconds(40);
		if (Clock::now() - level_time > std::chrono::seconds(2))
			level_time = Clock::now() - tick;
		for (; Clock::now() - level_time >= tick; level_time += tick) {
			level += (voice.level - level) * (voice.level > level ? 0.7f : 0.35f);
			levels.erase(levels.begin());
			levels.push_back(level);
		}
		const int bar = pen.px(3), step = pen.px(5), middle = y + pad + title.line / 2;
		int left = x + wide - pad - int(LEVEL_BARS) * step;
		for (float v : levels) {
			const int half = std::max<int>(pen.edge(), std::sqrt(v) * title.line / 2);
			session.driver->draw2DRectangle(v > 0.02f ? MINT : video::SColor(255, 70, 96, 75),
					{left, middle - half, left + bar, middle + half});
			left += step;
		}
	}
	int top = y + pad + title.line + pen.px(6);
	for (const auto &line : lines) {
		pen.write(body, line, x + pad, top, CREAM);
		top += body.line;
	}
	if (talking) {
		const auto key = utf8_to_wide(Workstation::binding("keymap_blockyos_talk"));
		pen.write(small, L"Release " + key + L" to finish     Esc  Cancel", x + pad,
				y + tall - pad - small.line, GOLD);
	}
}
