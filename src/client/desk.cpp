// SPDX-License-Identifier: MIT
// Copyright (c) 2026 BlockyOS contributors

#include "workstation.h"
#include "client.h"
#include "clientmap.h"
#include "localplayer.h"
#include "nodedef.h"
#include "inputhandler.h"
#include "fontengine.h"
#include "gui/guiFormSpecMenu.h"
#include "gui/mainmenumanager.h"
#include "panel.h"
#include "util/string.h"
#include <IVideoDriver.h>
#include <IGUIFont.h>
#include <json/json.h>
#include <linux/input-event-codes.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cmath>
#include <sstream>

namespace {
using std::string;
using std::to_string;

string caption(const string &name, size_t limit = 24)
{
	auto text = utf8_to_wide(name);
	for (auto &c : text)
		if (c < 32 || c == 127)
			c = ' ';
	if (text.size() > limit)
		text = text.substr(0, limit - 3) + L"...";
	return wide_to_utf8(text);
}

// Recessed edges and a lit upper lip match the in-world wooden inventory.
void panel(video::IVideoDriver *driver, core::rect<s32> r, video::SColor face)
{
	const int l = r.UpperLeftCorner.X, t = r.UpperLeftCorner.Y;
	const int b = r.LowerRightCorner.Y, right = r.LowerRightCorner.X;
	driver->draw2DRectangle({255, 34, 19, 17}, r);
	driver->draw2DRectangle({255, 232, 169, 84}, {l+2,t+2,right-2,b-2});
	driver->draw2DRectangle({255, 100, 52, 30}, {l+5,t+5,right-2,b-2});
	driver->draw2DRectangle(face, {l+5,t+5,right-5,b-5});
}

void plank(video::IVideoDriver *driver, int x, int y, int width, int height)
{
	const int unit = std::max(1, height/14);
	driver->draw2DRectangle({255, 100, 55, 29}, {x,y,x+width,y+height});
	for (int i = 0; i < 3; ++i) {
		const int top = y + (3*i+2)*unit;
		const int len = (4 + (i*7)%9)*unit;
		driver->draw2DRectangle({255, 118, 65, 33}, {x,top,x+len,top+unit});
		driver->draw2DRectangle({255, 118, 65, 33}, {x+width-len,top,x+width,top+unit});
	}
	for (int left : {x+2*unit, x+width-5*unit}) {
		const int top = y+height/2-unit;
		driver->draw2DRectangle({255, 54, 30, 23}, {left,top,left+3*unit,top+3*unit});
		driver->draw2DRectangle({255, 245, 190, 100}, {left,top,left+2*unit,top+2*unit});
	}
}

void highlight(video::IVideoDriver *driver, core::rect<s32> r)
{
	const int l = r.UpperLeftCorner.X, t = r.UpperLeftCorner.Y;
	const int b = r.LowerRightCorner.Y, right = r.LowerRightCorner.X;
	driver->draw2DRectangle({255, 202, 228, 145}, r);
	driver->draw2DRectangle({255, 42, 74, 41}, {l+2,t+2,right,b});
	driver->draw2DRectangle({255, 79, 115, 53}, {l+2,t+2,right-2,b-3});
}

// The programs behind named blocks. "get" is only a hint: it is offered when
// the session's own catalog lists it. The world supplies nothing but the node.
struct Screen {
	const char *node, *title;
	const char *app = "";
	const char *get = "", *get_label = "";
	const char *note = "";
};
constexpr const char *AGENT_NOTE = "It can read files and run commands as you.";
constexpr Screen screens[] = {
	{"blockyos:app_block", "App Block"},
	{"blockyos:app_store", "App Library"},
	{"blockyos:terminal", "Terminal", "terminal"},
	{"blockyos:browser", "Browser", "browser", "get:firefox", "Get Firefox"},
	{"blockyos:agent", "Agent", "agent"},
	{"blockyos:claude", "Claude", "agent:claude", "get:claude-code", "Get Claude"},
	{"blockyos:codex", "Codex", "agent:codex", "get:openai-codex", "Get Codex"},
	{"blockyos:editor", "Editor", "editor", "get-apps", "Get Apps", "It uses Neovim."},
	{"blockyos:monitor", "Monitor", "monitor", "get-apps", "Get Apps", "It uses btop."},
};

const Screen *findScreen(const string &node)
{
	for (auto &screen : screens)
		if (node == screen.node)
			return &screen;
	return nullptr;
}

const Screen *findApp(const string &app)
{
	for (auto &screen : screens)
		if (!app.empty() && app == screen.app)
			return &screen;
	return nullptr;
}

bool isAgent(const string &app)
{
	return app == "agent" || app.rfind("agent:", 0) == 0;
}

bool isGet(const string &app)
{
	return app == "get-apps" || app.rfind("get:", 0) == 0;
}

// Only the authenticated client's menu can choose a catalog entry. No node
// metadata, Lua form responses, titles or executable paths are inputs here.
class Picker final : public TextDest {
	std::vector<std::pair<string, string>> apps;
	std::shared_ptr<string> result;
	string offer, before_row, after_row;

	static string button(const string &pos, const string &name, const string &label)
	{
		return "button_exit[" + pos + ";" + name + ";" + label + "]";
	}

	// A saved world can put any named block here, so opening one always
	// takes a second, local choice.
	string confirm(const Screen &screen, const std::map<string, string> &catalog)
	{
		const bool installed = catalog.count(screen.app);
		string title, note, label;
		if (installed) {
			offer = screen.app;
			title = string("Open ") + screen.title + "?";
			label = "Open";
			if (isAgent(offer))
				note = AGENT_NOTE;
		} else {
			title = string(screen.title) + " isn't installed";
			if (catalog.count(screen.get)) {
				offer = screen.get;
				label = screen.get_label;
				note = screen.note;
			}
		}
		const string y = note.empty() ? "1.35" : "1.75";
		string form = "size[9.6," + string(note.empty() ? "2.8" : "3.2") + "]" + PANEL_STYLE +
				"set_focus[" + (offer.empty() ? "cancel" : "pick") + ";true]"
				"image[0.55,0.55;1.7,1.7;blockyos_slot.png;2]"
				"item_image[0.75,0.75;1.3,1.3;" + screen.node + "]"
				"style_type[label;font=bold;font_size=*1.2]label[2.65,0.85;" + title + "]"
				"style_type[label;font=normal;font_size=*1]label[2.65,1.38;" + note + "]";
		if (!offer.empty())
			form += goButton("pick") +
					button("2.65," + y + ";2.6,0.85", "pick", label);
		return form + button((offer.empty() ? "2.65," : "5.4,") + y + ";2.2,0.85", "cancel", "Cancel");
	}

	string choose(const std::map<string, string> &catalog)
	{
		// Installed apps first, then the ones to get.
		for (bool get : {false, true})
			for (auto &app : catalog)
				if (isGet(app.first) == get)
					apps.emplace_back(app);
		string form = "size[8.4,9.6]" + string(PANEL_STYLE) +
				"style_type[label;font=bold;font_size=*1.2]label[0.55,0.95;Choose an app]"
				"style_type[label;font=normal;font_size=*1]" +
				bareButton("close") + "image_button_exit[7.15,0.5;0.75,0.75;blockyos_close.png;close;;true;false]"
				"box[0.55,1.55;7.3,6.35;]";
		if (apps.empty())
			return form + "style_type[label;textcolor=#FFF8E4]label[0.85,2;No apps installed]" +
					button("5.65,8.2;2.2,0.85", "cancel", "Cancel");
		// Image numbers follow the screens table. Zero is any other app.
		form += "set_focus[apps;true]tablecolumns[image,padding=0.6,0=blockyos_app_generic.png";
		for (size_t i = 2; i < std::size(screens); i++)
			form += "," + to_string(i) + "=blockyos_" + string(screens[i].node).substr(9) + ".png";
		form += ";text,padding=0.8]table[0.6,1.6;7.2,6.25;apps;";
		for (size_t i = 0; i < apps.size(); i++) {
			auto *screen = findApp(apps[i].first);
			auto name = caption(apps[i].second, 40);
			str_formspec_escape(name);
			form += (i ? "," : "") + to_string(screen ? screen - screens : 0) + "," + name;
		}
		before_row = form + ";";
		after_row = "]" + goButton("open") + button("2.85,8.2;2.6,0.85", "open", "Open") +
				button("5.65,8.2;2.2,0.85", "cancel", "Cancel");
		return before_row + "1" + after_row;
	}

	size_t selected = 1;

public:
	FormspecFormSource *const source; // Owned by the menu, like this handler.

	Picker(const std::map<string, string> &catalog, const Screen &screen,
			std::shared_ptr<string> picked) : result(std::move(picked)), source(new FormspecFormSource(""))
	{
		source->setForm("formspec_version[6]" +
				(*screen.app ? confirm(screen, catalog) : choose(catalog)));
	}

	void gotText(const StringMap &fields) override
	{
		if (!offer.empty() && fields.count("pick")) {
			*result = offer;
			return;
		}
		bool open = fields.count("open");
		if (fields.count("apps")) {
			const TableEvent event(fields.at("apps"));
			selected = event.row;
			open = event.activated;
			// Resizing the window rebuilds the form. Keep the same row.
			source->setForm("formspec_version[6]" + before_row + to_string(selected) + after_row);
		}
		if (open && selected >= 1 && selected <= apps.size())
			*result = apps[selected - 1].first;
	}
};

// Read a short session-local ordering hint on F8. Only existing windows are
// sorted. This preference cannot start apps, focus them or inject keys.
std::vector<string> readOrder()
{
	const char *runtime = getenv("XDG_RUNTIME_DIR");
	if (!runtime || runtime[0] != '/')
		return {};
	const auto path = string(runtime) + "/blockyos/order";
	int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		return {};
	struct stat st{};
	char buf[256];
	ssize_t n = 0;
	if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
			!(st.st_mode & 0077) && st.st_size > 0 && st.st_size < (off_t)sizeof(buf))
		n = read(fd, buf, sizeof(buf));
	close(fd);
	if (n <= 0 || n != st.st_size)
		return {};
	std::istringstream stream(string(buf, n));
	std::vector<string> order;
	for (string role; stream >> role; )
		order.push_back(role == "claude" || role == "codex" ? "agent:" + role : role);
	return order;
}
}

void Workstation::showApps(Client *client, v3s16 pos, const std::string &node)
{
	const auto *screen = findScreen(node);
	if (!screen)
		return;
	choice = std::make_shared<Choice>(Choice{pos, node, ""});
	GUIFormSpecMenu *menu = nullptr;
	auto *handler = new Picker(catalog, *screen, std::shared_ptr<std::string>(choice, &choice->app));
	auto *form = handler->source;
	GUIFormSpecMenu::create(menu, client, device->getGUIEnvironment(), form, handler,
			"", client->getSoundManager());
	menu->setFormSpec(form->getForm(), InventoryLocation());
	menu->enableDesktopNavigation();
	menu->drop();
}

Workstation::Station *Workstation::addStation(v3s16 pos, const std::string &node, const std::string &app)
{
	Station *slot = nullptr;
	for (auto &s : stations) {
		if (s.socket || s.surface)
			continue;
		if (s.anchor == pos && s.role == app)
			return &s;
		if (&s != selected && s.opening < Clock::now())
			slot = &s;
	}
	if (!slot) {
		if (stations.size() >= 50)
			return nullptr;
		stations.emplace_back();
		slot = &stations.back();
	}
	*slot = Station{pos, node, nullptr, app};
	return slot;
}

void Workstation::activate(const Choice &launch)
{
	if (!catalog.count(launch.app) || mode != Mode::Walking)
		return;
	for (auto &s : stations) {
		// An app outlives a block removed by the world. Its next launch brings
		// it to the chosen block. Installers have only one window to return to.
		if (s.role != launch.app || !s.surface || !(s.lost || (isGet(s.role) && s.visible)))
			continue;
		if (s.lost) {
			s.anchor = launch.pos;
			s.node = launch.node;
			s.visible = true;
			s.lost = false;
		}
		openStation(s);
		return;
	}
	// The server may be about to remove a block that was just dug.
	if (dug == launch.pos && Clock::now() < dug_until)
		return;
	selected = addStation(launch.pos, launch.node, launch.app);
	if (!selected)
		return;
	const auto p = launch.pos;
	Json::Value msg;
	msg["type"] = "activate";
	msg["instance_token"] = "p" + std::to_string(p.X) + ":" + std::to_string(p.Y) + ":" + std::to_string(p.Z);
	msg["app_key"] = launch.app;
	deadline = Clock::now() + std::chrono::seconds(8);
	selected->opening = Clock::now() + std::chrono::seconds(30);
	mode = Mode::Starting;
	input->clear();
	sendMessage(msg.toStyledString());
}

bool Workstation::guardDig(Client *client, v3s16 pos)
{
	auto &map = client->getEnv().getClientMap();
	const auto &name = map.getNodeDefManager()->get(map.getNode(pos)).name;
	if (!isScreen(name) && name != stations[0].node)
		return false;
	if (!synced)
		return true; // Running apps are unknown until the session answers.
	if (auto *front = occupant(pos); front && front->surface && front->visible) {
		if (!closing)
			promptClose(*front, true);
		return true;
	}
	for (auto &s : stations) {
		if (s.anchor != pos || (s.socket && s.node != name))
			continue;
		// The fixed desk pair stays. A window may still arrive for the others.
		if (s.surface || s.socket || s.opening > Clock::now())
			return true;
	}
	dug = pos;
	dug_until = Clock::now() + std::chrono::milliseconds(500);
	return false;
}

std::vector<Workstation::Station *> Workstation::windows()
{
	std::vector<Station *> list;
	for (auto &station : stations)
		if (station.texture && station.visible)
			list.push_back(&station);
	auto rank = [this](Station *s) {
		return std::find(order.begin(), order.end(), manual_order ?
				std::to_string(s->surface) : s->role);
	};
	std::stable_sort(list.begin(), list.end(), [&](Station *a, Station *b) {
		return rank(a) < rank(b);
	});
	return list;
}

void Workstation::arrange(int key)
{
	if (key == KEY_F8) {
		tiled = !tiled;
		if (tiled) {
			manual_order = false;
			order = readOrder();
		}
		return;
	}
	auto list = windows();
	auto it = std::find(list.begin(), list.end(), selected);
	if (it == list.end() || list.size() < 2)
		return;
	auto next = it + 1 == list.end() ? list.begin() : it + 1;
	if (key == KEY_F7) {
		selected = *next;
		focus();
	} else {
		std::iter_swap(it, next);
		order.clear();
		for (auto *s : list)
			order.push_back(std::to_string(s->surface));
		manual_order = true;
		tiled = true;
	}
}

void Workstation::drawWindows()
{
	auto list = tiled ? windows() : std::vector<Station *>{selected};
	auto active = std::find(list.begin(), list.end(), selected);
	if (active == list.end())
		return;
	const size_t first = (active - list.begin()) / 4 * 4;
	const size_t count = std::min<size_t>(4, list.size() - first);
	const auto screen = driver->getScreenSize();
	const int sw = screen.Width, sh = screen.Height;
	const int cols = count > 1 ? 2 : 1, rows = count > 2 ? 2 : 1;
	auto *font = g_fontengine->getFont();
	const int bar = g_fontengine->getTextHeight() + 16;
	const int cw = (sw - 20) / cols, ch = (sh - bar - 24) / rows;
	const video::SColor cream(255, 255, 245, 215), gold(255, 239, 174, 79);
	const video::SColor ink(255, 38, 26, 22), mint(255, 191, 234, 142);
	driver->draw2DRectangle(video::SColor(120, 13, 24, 21), {0, 0, sw, sh});
	for (size_t i = 0; i < count; i++) {
		auto &s = *list[first + i];
		// Reflow the actual Wayland surface when a tile changes shape. F9 can
		// still override the size until the next layout or screen change.
		const int width = cw - 26, height = ch - bar - 20;
		if (width < 1 || height < 1)
			continue;
		const float zoom = std::max({1.f, width * cols / 1100.f, height * rows / 680.f});
		const v2s32 fit(width / zoom, height / zoom);
		if (s.layout_size != fit) {
			s.layout_size = fit;
			if (!sendMessage(R"({"type":"resize","surface":)" + to_string(s.surface) +
					R"(,"width":)" + to_string(fit.X) + R"(,"height":)" + to_string(fit.Y) + "}"))
				return;
		}
		auto size = s.texture->getSize();
		const float scale = std::min(float(width) / size.Width, float(height) / size.Height);
		if (scale <= 0)
			continue;
		const int w = size.Width * scale, h = size.Height * scale;
		const int x = 10 + (i % cols) * cw + (cw - w) / 2;
		const int y = 10 + (i / cols) * ch + (ch - h + bar) / 2;
		const bool current = &s == selected;
		driver->draw2DRectangle(ink, {x-7, y-bar-7, x+w+7, y+h+7});
		driver->draw2DRectangle(current ? gold : video::SColor(255, 120, 83, 57),
				{x-5, y-bar-5, x+w+5, y+h+5});
		driver->draw2DRectangle(video::SColor(255, 76, 43, 26),
				{x-3, y-bar-3, x+w+3, y+h+3});
		driver->draw2DRectangle(current ? mint : ink, {x+8, y-bar/2-5, x+18, y-bar/2+5});
		auto app = catalog.find(s.role);
		const auto name = utf8_to_wide(caption(app == catalog.end() ? s.role : app->second));
		core::rect<s32> title(x+28, y-bar, x+w-5, y);
		font->draw(name.c_str(), title, current ? cream : gold, false, true, &title);
		driver->draw2DImage(s.texture, {x, y, x+w, y+h}, {0, 0, (s32)size.Width, (s32)size.Height});
		if (current && cursor_x >= 0 && cursor_y >= 0) {
			const int px = x + std::min(w-1, int(cursor_x * scale));
			const int py = y + std::min(h-1, int(cursor_y * scale));
			for (int j = 0; j < 14; j++) {
				driver->draw2DRectangle(ink, {px, py+j, px+j/2+4, py+j+1});
				if (j > 1 && j < 12)
					driver->draw2DRectangle(cream, {px+1, py+j, px+j/2+2, py+j+1});
			}
		}
	}
	const wchar_t *hint = tiled ?
			L"F6  Swap     F7  Next     F8  Solo     F9  Resize     F10  Close     Esc  Walk" :
			L"F6  Swap     F7  Next     F8  Tile     F9  Resize     F10  Close     Esc  Walk";
#ifdef BLOCKYOS_AGENT_APPS
	std::wstring request;
	if (!waiting.empty()) {
		const auto &p = waiting.begin()->second;
		request = utf8_to_wide(p.who + " wants to use " +
				(p.own ? "its own Browser" : p.app) + ".    Esc to answer");
		hint = request.c_str();
	}
#endif
	if (selected->save_requested)
		hint = L"Still open.  Ctrl+[  then  :w name.txt  and Enter to save";
	const int r = std::min(sw / 2, (int)font->getDimension(hint).Width / 2 + 18);
	const core::rect<s32> help(sw/2-r, sh-bar-8, sw/2+r, sh-8);
	panel(driver, help, {255, 64, 37, 24});
	font->draw(hint, help, cream, true, true, &help);
}

namespace {
struct Shortcut {
	int code;
	const char *keys;
	const char *app;
};
constexpr Shortcut shortcuts[] = {
	{KEY_ENTER, "Super+Enter", "terminal"},
	{KEY_A, "Super+Shift+A", "agent"},
	{KEY_B, "Super+Shift+B", "browser"},
	{KEY_N, "Super+Shift+N", "editor"},
	{KEY_F, "Super+Shift+F", "files"},
	{KEY_M, "Super+Shift+M", "monitor"},
};
}

void Workstation::listCommands(bool exact)
{
	block_app.clear();
	choose_block = false;
	rows.clear();
	cursor = 0;
	message.clear();
	auto add = [&](Row row) {
		if (exact && row.app != query)
			return;
		const auto terms = row.settings ? row.title + " system settings" :
				row.title + " " + row.keys + " " + row.app;
		if (lowercase(terms).find(lowercase(query))
				!= std::string::npos)
			rows.push_back(std::move(row));
	};
	if (guide) {
		add({"Search installed apps", "Tab / Super+Space", ""});
		add({"Search shortcuts", "Super+K / Ctrl+K", ""});
		add({"Choose a block for an app", "Shift+Enter", ""});
		auto key = [](const char *action) { return binding(std::string("keymap_") + action, true); };
		add({"Open app or chest", "Enter / " + key("place"), ""});
		add({"Walk", key("forward") + " " + key("left") + " " + key("backward") + " " + key("right"), ""});
		add({"Look", key("camera_yaw_left") + " " + key("camera_pitch_up") + " " +
				key("camera_pitch_down") + " " + key("camera_yaw_right"), ""});
		add({"Jump / sneak", key("jump") + " / " + key("sneak"), ""});
		add({"Sprint forward", key("aux1") + "+" + key("forward"), ""});
		add({"Inventory and crafting", key("inventory"), ""});
		add({"Search inventory", "Ctrl+F", ""});
		add({"Select slots / transfer stack", "Arrows / Shift+Enter", ""});
		add({"Pick up or put down / split", "Enter / Space", ""});
		add({"Dig / place or use", key("dig") + " / " + key("place"), ""});
		add({"Drop one / drop stack", key("drop") + " / " + key("aux1") + "+" + key("drop"), ""});
		add({"Select hotbar / change view", "1-9 / " + key("camera_mode"), ""});
		add({"Close app you see / are using", "Super+W / F10", ""});
		add({"Choose in a close prompt", "Arrows / Enter / Esc", ""});
		add({"Swap / switch / tile / resize app", "F6 / F7 / F8 / F9", ""});
		add({"Walk / pause and settings", "Esc", ""});
		add({"Add sets of apps, in Terminal", "blockyos-profile", ""});
		add({"Change default agent, in Terminal", "blockyos-agent --choose", ""});
	}
	if (!guide && !exact && !query.empty())
		add({"BlockyOS Settings", "Esc > Settings", "", true});
	for (auto &entry : catalog) {
		std::string keys;
		for (auto &shortcut : shortcuts)
			if (entry.first == shortcut.app)
				keys = shortcut.keys;
		if (!guide && entry.first.rfind("desktop:", 0) == 0)
			keys = caption(entry.first.substr(8)) + "  /  Desktop";
		if (!guide || !keys.empty())
			add({caption(entry.second), keys, entry.first});
	}
	// The built-in Editor owns the save menu. A partial match such as
	// "Text Editor" must not silently redirect that exact search.
	if (!guide && !exact && !query.empty()) {
		const auto term = lowercase(query);
		std::stable_partition(rows.begin(), rows.end(), [&](const Row &row) {
			return row.settings || row.app == term;
		});
	}
}

bool Workstation::shortcut(const SEvent &event, int code)
{
	const auto &key = event.KeyInput;
	if (code == KEY_LEFTMETA || code == KEY_RIGHTMETA) {
		super = key.PressedDown;
		return true;
	}
	if (closing) {
		if (key.PressedDown)
			closeKey(code, key.Shift);
		return true;
	}
	if (!key.PressedDown)
		return palette;
	if (!palette) {
		bool exact = false;
		if (code == KEY_TAB || (super && code == KEY_SPACE) ||
				((super || key.Control) && code == KEY_K)) {
			guide = code == KEY_K;
			query.clear();
		} else {
			if (!super)
				return false;
			for (auto &shortcut : shortcuts) {
				if (code != shortcut.code || key.Shift != (code != KEY_ENTER))
					continue;
				if (code == KEY_ENTER || code == KEY_A) {
					query = shortcut.app;
					guide = false;
					listCommands(true);
					pending_app = shortcut.app;
					input->clear();
					return true;
				}
				// The direct session requires a physical confirmation for a new app.
				guide = false;
				query = shortcut.app;
				exact = true;
				palette = true;
				break;
			}
			if (!palette)
				return code != KEY_W || !targeted || !targeted->surface;
		}
		palette = true;
		input->clear();
		listCommands(exact);
		if (exact && rows.empty()) {
			const auto *app = findApp(query);
			message = std::string(app ? app->title : "That app") + " isn't installed.";
			if (app && catalog.count(app->get))
				rows.push_back({app->get_label, "", app->get});
		}
		return true;
	}
	if (!block_app.empty()) {
		if (code == KEY_ESC || code == KEY_BACKSPACE) {
			pending_app.clear();
			block_app.clear();
			message.clear();
		} else if (!blocks.empty()) {
			auto &block = blocks[block_cursor];
			if (code == KEY_UP || code == KEY_DOWN) {
				block_cursor = (block_cursor + (code == KEY_UP ? blocks.size() - 1 : 1)) % blocks.size();
				message.clear();
			} else if (code == KEY_ENTER) {
				pending_app = block_app;
			} else if (super && code == KEY_W && block.surface) {
				auto *s = occupant(block.pos);
				if (s && s->surface == block.surface)
					promptClose(*s);
			}
		}
		return true;
	}
	if (code == KEY_ESC) {
		palette = false;
		input->clear();
	} else if (code == KEY_TAB) {
		guide = !guide;
		query.clear();
		listCommands();
	} else if (code == KEY_UP || code == KEY_DOWN) {
		if (!rows.empty())
			cursor = (cursor + (code == KEY_UP ? rows.size() - 1 : 1)) % rows.size();
	} else if (code == KEY_ENTER) {
		if (cursor < rows.size() && rows[cursor].settings) {
			palette = false;
			input->clear();
			g_gamecallback->openSettings();
		} else if (cursor < rows.size() && !rows[cursor].app.empty()) {
			choose_block = key.Shift;
			pending_app = rows[cursor].app;
			palette = false;
		}
	} else if (code == KEY_BACKSPACE && !query.empty()) {
		query.pop_back();
		listCommands();
	} else if (key.Char >= 32 && key.Char <= 126 && query.size() < 36 && !key.Control) {
		query += char(key.Char);
		listCommands();
	}
	return true;
}

Workstation::Station *Workstation::occupant(v3s16 pos)
{
	// Surface IDs increase in creation order. Slots can be reused in any order.
	Station *front = nullptr;
	for (auto &s : stations) {
		if (s.anchor != pos || (!s.surface && !s.socket))
			continue;
		if (!front || std::make_pair(s.texture != nullptr, s.surface) >
				std::make_pair(front->texture != nullptr, front->surface))
			front = &s;
	}
	return front;
}

void Workstation::listBlocks(Client *client, const std::string &app)
{
	blocks.clear();
	block_cursor = 0;
	block_app = app;
	palette = true;
	message.clear();
	auto &env = client->getEnv();
	auto &map = env.getClientMap();
	const auto *def = map.getNodeDefManager();
	const v3s16 here = floatToInt(env.getLocalPlayer()->getPosition(), BS);
	const v3s16 radius(8, 5, 8);
	auto add = [&](v3s16 pos, MapNode n) {
		const auto &node = def->get(n).name;
		if (!isScreen(node))
			return true;
		auto *s = occupant(pos);
		if (s && s->socket)
			return true; // The two dedicated login-session displays stay reserved.
		const auto *screen = findScreen(node);
		const int steps = std::lround(std::sqrt(float(pos.getDistanceFromSQ(here))));
		std::string title = std::string(screen ? screen->title : "App Block") + "   " +
				to_string(steps) + (steps == 1 ? " block away" : " blocks away");
		auto name = s ? catalog.find(s->role) : catalog.end();
		std::string status = s ? "In use   " +
				caption(name == catalog.end() ? s->role : name->second) : "Free";
		blocks.push_back({pos, node, title, status, s ? s->surface : 0});
		return true;
	};
	map.forEachNodeInArea(here - radius, here + radius, add);
	for (v3s16 pos : {v3s16(0,1,3), v3s16(0,2,3), v3s16(1,2,3), v3s16(2,2,3)})
		if (!core::aabbox3d<s16>(here - radius, here + radius).isPointInside(pos))
			add(pos, map.getNode(pos));
	auto rank = [&](const Destination &block) {
		const bool generic = block.node == "blockyos:app_block" || block.node == "blockyos:app_store";
		return std::make_pair(block.surface ? 2 : generic ? 0 : 1,
				block.pos.getDistanceFromSQ(here));
	};
	std::stable_sort(blocks.begin(), blocks.end(), [&](const auto &a, const auto &b) {
		return rank(a) < rank(b);
	});
}

void Workstation::launchShortcut(Client *client, const std::string &app)
{
	palette = false;
	message.clear();
	if (!catalog.count(app)) {
		palette = true;
		block_app.clear();
		message = "That app isn't installed.";
		return;
	}
	auto &map = client->getEnv().getClientMap();
	const auto *def = map.getNodeDefManager();
	auto launch = [&](v3s16 pos, const std::string &node) {
		activate({pos, node, app});
		launcher_start = mode == Mode::Starting;
		if (mode == Mode::Walking && ready) {
			palette = true;
			message = dug == pos && Clock::now() < dug_until ? "That block changed. Choose again." :
					"Too many apps are open. Close one first.";
		}
	};
	if (!block_app.empty()) {
		// A stale picker must never replace a new occupant or launch on a changed block.
		const auto &block = blocks[block_cursor];
		auto *s = occupant(block.pos);
		if (block.node != def->get(map.getNode(block.pos)).name ||
				(s ? s->surface : 0) != block.surface || (s && s->socket)) {
			listBlocks(client, app);
			message = "That block changed. Choose again.";
		} else if (s) {
			openStation(*s);
		} else {
			launch(block.pos, block.node);
		}
		return;
	}
	if (!choose_block) {
		for (auto &s : stations) {
			if (s.role == app && s.visible && occupant(s.anchor) == &s) {
				openStation(s);
				return;
			}
		}
		const auto role = app == "agent:codex" || app == "agent:claude" ? app.substr(6) : app;
		if (screen && !occupant(*screen)) {
			const auto &node = def->get(map.getNode(*screen)).name;
			if (node == "blockyos:app_block" || node == "blockyos:app_store" ||
					node == "blockyos:" + role) {
				launch(*screen, node);
				return;
			}
		}
		for (v3s16 pos : {v3s16(0,2,3), v3s16(1,2,3), v3s16(2,2,3)}) {
			const auto &node = def->get(map.getNode(pos)).name;
			if (!occupant(pos) && isScreen(node) && node == "blockyos:" + role) {
				launch(pos, node);
				return;
			}
		}
	}
	listBlocks(client, app);
}

void Workstation::drawPalette()
{
	const auto screen = driver->getScreenSize();
	auto *font = g_fontengine->getFont();
	const int line = g_fontengine->getTextHeight() + 16;
	const int visible = std::clamp(int(screen.Height) / line - 5, 1, 9);
	const int width = std::min(40 * int(g_fontengine->getTextHeight()), int(screen.Width) - 20);
	const int height = (visible + 4) * line;
	const int x = (int(screen.Width) - width) / 2, y = (int(screen.Height) - height) / 2;
	const video::SColor cream(255, 255, 245, 215), gold(255, 239, 174, 79);
	const video::SColor mint(255, 191, 234, 142), ink(255, 25, 50, 41);
	driver->draw2DRectangle({140, 9, 17, 16}, {0, 0, int(screen.Width), int(screen.Height)});
	panel(driver, {x-7,y-7,x+width+7,y+height+7}, ink);
	plank(driver, x, y, width, line);
	auto label = [&](int row, const std::string &text, video::SColor color, bool right = false) {
		auto wide = utf8_to_wide(text);
		const int pad = row == 0 ? line/2 : 16;
		int left = right ? std::max(x+pad, x+width-pad-int(font->getDimension(wide.c_str()).Width)) : x+pad;
		core::rect<s32> rect(left, y+row*line, x+width-12, y+(row+1)*line);
		font->draw(wide.c_str(), rect, color, false, true, &rect);
	};
	const bool picking = !block_app.empty();
	const size_t index = picking ? block_cursor : cursor;
	const size_t total = picking ? blocks.size() : rows.size();
	label(0, picking ? "Choose a block" : guide ? "Keyboard shortcuts" : "Apps", mint);
	label(0, to_string(total ? index+1 : 0) + " / " + to_string(total), gold, true);
	driver->draw2DRectangle({255, 73, 48, 31}, {x+8,y+line,x+width-8,y+2*line});
	if (picking) {
		auto name = catalog.find(block_app);
		label(1, "Open   " + caption(name == catalog.end() ? block_app : name->second), cream);
	} else {
		label(1, query.empty() ? "Search" : query + "_", cream);
	}
	const size_t first = index / visible * visible;
	for (size_t i = first; i < total && i < first+visible; ++i) {
		const int r = int(i-first)+2;
		if (i == index)
			highlight(driver, {x+8,y+r*line,x+width-8,y+(r+1)*line});
		label(r, picking ? blocks[i].label : rows[i].title, cream);
		label(r, picking ? blocks[i].status : rows[i].keys, gold, true);
	}
	if (!total)
		label(2, picking ? "No app blocks nearby. Place one first." : "No matches", cream);
	if (picking) {
		const bool busy = total && blocks[index].surface;
		label(visible+2, message, mint);
		label(visible+3, busy ? "Enter   Go to app      Super+W   Close it      Esc   Back" :
				total ? "Enter   Open here      Esc   Back" : "Esc   Back", gold);
		return;
	}
	const std::string app = cursor < rows.size() ? rows[cursor].app : "";
	label(visible+2, !message.empty() ? message : isAgent(app) ? AGENT_NOTE : "", mint);
	label(visible+3, guide ? "Tab   Apps      Esc   Close" : app.empty() ?
			"Enter   Open      Tab   Shortcuts      Esc   Close" :
			"Enter   Open      Shift+Enter   Choose block      Tab   Shortcuts      Esc   Close", gold);
}

void Workstation::promptClose(Station &station, bool block)
{
	if (!station.visible || !station.surface)
		return;
	resume_on_cancel = mode == Mode::Typing;
	leave();
	if (!ready || !station.surface)
		return;
	closing = &station;
	close_block = block;
	close_choice = 0;
	super = false;
	input->clear();
}

void Workstation::closeKey(int code, bool shift)
{
	if (code == KEY_UP || code == KEY_LEFT || (code == KEY_TAB && shift))
		close_choice = (close_choice + 2) % 3;
	else if (code == KEY_DOWN || code == KEY_RIGHT || code == KEY_TAB)
		close_choice = (close_choice + 1) % 3;
	else if (code == KEY_S)
		close_choice = 1;
	else if (code == KEY_D && closing->role == "editor")
		close_choice = 2;
	else if (code == KEY_C || code == KEY_ESC || code == KEY_ENTER || code == KEY_SPACE) {
		auto *station = closing;
		closing = nullptr;
		input->clear();
		if (code == KEY_C || code == KEY_ESC || close_choice == 0) {
			if (resume_on_cancel)
				openStation(*station);
			return;
		}
		const bool editor = station->role == "editor";
		const bool save = close_choice == 1;
		const auto surface = station->surface;
		if (editor || save || resume_on_cancel) {
			palette = false;
			block_app.clear();
			station->save_requested = editor && save;
			openStation(*station);
			if ((!editor && save) || !ready)
				return; // Other applications own their save commands.
		}
		Json::Value request;
		request["type"] = editor ? "editor_close" : "close";
		request["surface"] = surface;
		if (editor)
			request["save"] = save;
		else if (close_block)
			request["all_windows"] = true;
		if (sendMessage(request.toStyledString()) && palette)
			message = "Asked the app to close. It may need you to save.";
	}
}

void Workstation::drawClose()
{
	const auto screen = driver->getScreenSize();
	const int sw = screen.Width, sh = screen.Height;
	FontSpec spec(g_fontengine->getDefaultFontSize() + 2, FM_Standard, false, false);
	spec.allow_server_media = false;
	auto *font = g_fontengine->getFont(spec);
	const int height = g_fontengine->getTextHeight(spec);
	const int line = std::min(height + 24, sh / 8);
	const int w = std::min(sw - 32, height * 32);
	const bool editor = closing->role == "editor";
	const int lines = editor ? 7 : 6;
	const int x = (sw-w)/2, y = (sh-line*lines)/2;
	const video::SColor cream(255, 255, 245, 215), gold(255, 247, 195, 109);
	driver->draw2DRectangle({152, 13, 20, 16}, {0,0,sw,sh});
	panel(driver, {x-8,y-8,x+w+8,y+lines*line+8}, {255, 54, 32, 23});
	auto label = [&](int row, const std::string &text, video::SColor color) {
		auto wide = utf8_to_wide(text);
		core::rect<s32> box(x+8, y+row*line, x+w-8, y+(row+1)*line);
		font->draw(wide.c_str(), box + v2s32(2,2), {255, 30, 16, 14}, true, true, &box);
		font->draw(wide.c_str(), box, color, true, true, &box);
	};
	const auto name = catalog.find(closing->role);
	plank(driver, x, y, w, line);
	label(0, "Close " + caption(name == catalog.end() ? closing->role : name->second) + "?", gold);
	label(1, editor ? "Save changes before closing?" : "Unsaved work may be lost.", cream);
	for (int i = 0; i < 3; ++i) {
		const int top = y+(i+2)*line;
		core::rect<s32> box(x+22, top+2, x+w-22, top+line-2);
		if (i == close_choice)
			highlight(driver, box);
		else
			panel(driver, box, {255, 103, 61, 37});
		std::string action = i == 0 ? "[C]  Cancel" :
				i == 1 ? (editor ? "[S]  Save all and close" : "[S]  Go back and save") :
				(editor ? "[D]  Discard all edits" : close_block ? "Close all windows" : "Close app");
		label(i+2, i == close_choice ? ">  " + action + "  <" : action, cream);
	}
	if (editor)
		label(5, "New file?  Ctrl+[  then  :w name.txt  and Enter", gold);
	label(lines-1, "Up / Down, then Enter", gold);
}

#ifdef BLOCKYOS_AGENT_APPS
// Use the launcher's screen and occupancy rules, without opening its
// picker or sending an activation. Only the compositor can launch.
std::optional<v3s16> Workstation::browserBlock(u32 agent)
{
	for (auto &s : stations) {
		if (s.surface != agent || !s.visible)
			continue;
		auto &map = game->getEnv().getClientMap();
		const auto *def = map.getNodeDefManager();
		const v3s16 radius(8, 5, 8);
		std::optional<v3s16> best;
		map.forEachNodeInArea(s.anchor - radius, s.anchor + radius, [&](v3s16 pos, MapNode n) {
			if (!(dug == pos && Clock::now() < dug_until) && !occupant(pos) &&
					isScreen(def->get(n).name) &&
					(!best || pos.getDistanceFromSQ(s.anchor) < best->getDistanceFromSQ(s.anchor)))
				best = pos;
			return true;
		});
		return best;
	}
	return {};
}

void Workstation::drawPermission()
{
	const auto screen = driver->getScreenSize();
	const int sw = screen.Width, sh = screen.Height;
	FontSpec spec(g_fontengine->getDefaultFontSize() + 2, FM_Standard, false, false);
	spec.allow_server_media = false;
	auto *font = g_fontengine->getFont(spec);
	const int line = g_fontengine->getTextHeight(spec) + 24;
	const auto question = utf8_to_wide("Let " + permission->who + " use " +
			(permission->own ? "its own Browser" : permission->app) + "?");
	const auto hint = L"Up / Down to choose     Super+Esc to stop";
	const int rows = permission->own ? 6 : 5;
	const int w = std::max({line * 11, (int)font->getDimension(question.c_str()).Width + 48,
			(int)font->getDimension(hint).Width + 48});
	if (sw < w + 16 || sh < line * (rows * 2 - 5) + 16) {
		answerPermission(false);
		return;
	}
	const int x = (sw-w)/2, y = (sh-line*5)/2;
	const video::SColor cream(255, 255, 245, 215), gold(255, 247, 195, 109);
	driver->draw2DRectangle({110, 13, 20, 16}, {0,0,sw,sh});
	panel(driver, {x-8,y-8,x+w+8,y+rows*line+8}, {255, 54, 32, 23});
	plank(driver, x, y, w, line);
	font->draw(question.c_str(), {x,y,x+w,y+line}, gold, true, true);
	font->draw(permission->own ? L"Separate profile. Cleared on close." : L"All tabs and signed-in accounts in this window",
			{x,y+line,x+w,y+2*line}, cream, true, true);
	auto now = Clock::now();
	if (permission->visible == Clock::time_point{}) {
		permission->visible = permission->arm_start = now;
		// Cancel is centred, including on the compositor's software cursor.
		if (auto *cursor = device->getCursorControl())
			cursor->setPosition(sw / 2, sh / 2);
		actionstream << "BlockyOS app permission visible" << std::endl;
	}
	for (int i = 0; i < rows - 3; ++i) {
		const int top = y+(i+2)*line;
		core::rect<s32> box(x+22, top+2, x+w-22, top+line-2);
		if (i == permission->allow)
			highlight(driver, box);
		else
			panel(driver, box, {255, 103, 61, 37});
		if (i == 2)
			permission->always_box = box;
		else if (i)
			permission->allow_box = box;
		else
			permission->cancel_box = box;
		const wchar_t *allow = i == 2 ? L"Always allow (wait)" : L"Allow this time (wait)";
		if (permission->ready(now))
			allow = permission->over_allow == i && !permission->entered ?
					L"Move off Allow, then back" :
					i == 2 ? L"Always allow   Hold for 1s" : L"Allow this time   Hold for 1s";
		font->draw(i ? allow : L"Cancel", box, cream, true, true);
	}
	font->draw(hint, {x,y+(rows-1)*line,x+w,y+rows*line}, gold, true, true);
	if (permission->holding != Clock::time_point{}) {
		// A stalled frame can have a release queued behind it.
		permission->held += std::min<Clock::duration>(
				now - permission->holding, std::chrono::milliseconds(100));
		permission->holding = now;
		const auto held = std::chrono::duration<float>(permission->held).count();
		const auto &box = permission->allow == 2 ? permission->always_box : permission->allow_box;
		const int left = box.UpperLeftCorner.X, bottom = box.LowerRightCorner.Y;
		const int width = box.getWidth() * std::min(held, 1.0f);
		driver->draw2DRectangle(gold, {left, bottom-5, left+width, bottom});
		if (permission->held >= std::chrono::seconds(1))
			answerPermission(active && device->isWindowFocused() && !isMenuActive());
	}
}

void Workstation::drawAccess()
{
	if (grants.empty())
		return;
	FontSpec spec(g_fontengine->getDefaultFontSize(), FM_Standard, false, false);
	spec.allow_server_media = false;
	auto *font = g_fontengine->getFont(spec);
	int y = 14;
	for (const auto &[id, grant] : grants) {
		auto text = utf8_to_wide(grant.who + " is using " + (grant.own ? "its own Browser" : grant.app) + "    Super+Esc to stop");
		const auto size = font->getDimension(text.c_str());
		const core::rect<s32> box(14, y, 38 + size.Width, y + size.Height + 16);
		driver->draw2DRectangle({255, 54, 32, 23}, box);
		font->draw(text.c_str(), box, {255, 255, 194, 56}, true, true);
		y += size.Height + 18;
	}
}
#endif
