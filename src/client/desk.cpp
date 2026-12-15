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
#include "util/string.h"
#include <IVideoDriver.h>
#include <IGUIFont.h>
#include <json/json.h>
#include <linux/input-event-codes.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cctype>
#include <sstream>

namespace {
using std::string;
using std::to_string;

string caption(const string &name)
{
	auto text = utf8_to_wide(name);
	for (auto &c : text)
		if (c < 32 || c == 127)
			c = ' ';
	if (text.size() > 24)
		text = text.substr(0, 21) + L"...";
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

// Only the authenticated client's menu can choose a catalog entry. No node
// metadata, Lua form responses, titles or executable paths are inputs here.
class Picker final : public TextDest {
	FormspecFormSource &source;
	std::vector<std::pair<string, string>> apps;
	std::shared_ptr<string> result;
	const string wanted;
	size_t page = 0;
	static constexpr size_t count = 8;

	void draw()
	{
		const bool single = !wanted.empty();
		string form = "formspec_version[6]size[12,7.8]bgcolor[#193229;both;#10251C88]"
				"box[0,0;12,7.8;#2C1B15FF]box[0.09,0.09;11.82,7.62;#C17B40FF]"
				"box[0.19,0.19;11.62,7.42;#193229FF]box[0.19,0.19;11.62,1.35;#492A1BFF]"
				"image[0.55,0.42;0.91,0.91;blockyos_" +
				(single ? (wanted.rfind("agent:", 0) == 0 ? wanted.substr(6) : wanted) :
						string("app_generic")) + ".png]"
				"style_type[label;textcolor=#FFF3D6;font=bold]label[1.72,0.88;Open on this block]"
				"style_type[button;bgcolor=#795338;textcolor=#FFF8E4]"
				"style_type[button:hovered;bgcolor=#78964E]style_type[button:focused;bgcolor=#557F38]"
				"button_exit[9.18,0.45;2.2,0.8;cancel;Cancel   Esc]"
				"style_type[label;font=normal;textcolor=#D6E7C3]";
		if (apps.empty()) {
			form += "label[0.75,2.35;This app is unavailable in your Linux session.]"
					"label[0.75,3.15;Use an App Block to choose an installed application.]";
		} else {
			form += "set_focus[pick0;true]";
		}
		for (size_t i = 0; i < count && page * count + i < apps.size(); i++) {
			auto name = caption(apps[page * count + i].second);
			str_formspec_escape(name);
			form += "button_exit[" + to_string(0.65 + (i%2)*5.45) + "," +
					to_string(1.94 + (i/2)*1.05) + ";5.25,0.87;pick" + to_string(i) +
					";" + name + "]";
		}
		if (page)
			form += "button[0.65,6.42;2.2,0.8;prev;Previous]";
		if ((page + 1) * count < apps.size())
			form += "button[9.15,6.42;2.2,0.8;next;Next]";
		if (wanted.rfind("agent", 0) == 0 && !apps.empty()) {
			form += "label[0.72,3.68;This agent can read files and run commands as you.]"
					"label[0.72,4.45;Use its own sign-in and permission prompts.]";
		} else if (single && !apps.empty()) {
			form += "label[0.72,3.68;F7  Switch windows	 F8  Tile	 Esc  Return to the world]";
		} else if (apps.size() > count) {
			form += "label[5.4,6.82;" + to_string(page + 1) + " / " +
					to_string((apps.size() + count - 1) / count) + "]";
		}
		source.setForm(form);
	}

public:
	Picker(FormspecFormSource &form, const std::map<string, string> &catalog,
			string filter, std::shared_ptr<string> picked) :
			source(form), result(std::move(picked)), wanted(std::move(filter))
	{
		for (auto &app : catalog)
			if (wanted.empty() || wanted == app.first)
				apps.push_back(app);
		draw();
	}

	void gotText(const StringMap &fields) override
	{
		for (size_t i = 0; i < count && page * count + i < apps.size(); i++) {
			if (fields.count("pick" + to_string(i))) {
				*result = apps[page * count + i].first;
				return;
			}
		}
		if (fields.count("prev") && page)
			page--;
		else if (fields.count("next") && (page + 1) * count < apps.size())
			page++;
		else
			return;
		draw();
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
	std::string filter = node.substr(9);
	if (filter == "app_block" || filter == "app_store")
		filter.clear();
	if (filter == "claude" || filter == "codex")
		filter = "agent:" + filter;
	choice = std::make_shared<Choice>(Choice{pos, node, ""});
	GUIFormSpecMenu *menu = nullptr;
	auto *form = new FormspecFormSource("");
	auto *handler = new Picker(*form, catalog, filter, std::shared_ptr<std::string>(choice, &choice->app));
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
		if (&s != selected)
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
	selected = addStation(launch.pos, launch.node, launch.app);
	if (!selected)
		return;
	const auto p = launch.pos;
	Json::Value msg;
	msg["type"] = "activate";
	msg["instance_token"] = "p" + std::to_string(p.X) + ":" + std::to_string(p.Y) + ":" + std::to_string(p.Z);
	msg["app_key"] = launch.app;
	deadline = Clock::now() + std::chrono::seconds(8);
	mode = Mode::Starting;
	input->clear();
	sendMessage(msg.toStyledString());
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
		add({"Choose an app block in launcher", "Shift+Enter", ""});
		auto key = [](const char *action) { return binding(std::string("keymap_") + action, true); };
		add({"Open targeted app or chest", "Enter / " + key("place"), ""});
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
		add({"Close targeted / focused app", "Super+W / F10", ""});
		add({"Save, discard or cancel close", "Arrows / Enter / Esc", ""});
		add({"Swap / switch / tile / resize app", "F6 / F7 / F8 / F9", ""});
		add({"Walk / pause and settings", "Esc", ""});
		add({"Essentials or Full in Terminal", "blockyos-profile", ""});
		add({"Choose agent in Terminal", "blockyos-agent --choose", ""});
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
		if (exact && rows.empty())
			message = "Unavailable. Use blockyos-profile in Terminal.";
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
	for (auto &station : stations)
		if (station.anchor == pos && (station.surface || station.socket))
			return &station;
	return nullptr;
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
		const bool generic = node == "blockyos:app_block" || node == "blockyos:app_store";
		std::string title = generic ? "App Block" : node.substr(9) + " block";
		title[0] = std::toupper(static_cast<unsigned char>(title[0]));
		if (pos.Z == 3 && pos.X >= 0 && pos.X <= 2 && (pos.Y == 1 || pos.Y == 2))
			title = "Desk / " + title;
		title += "   (" + to_string(pos.X) + ", " + to_string(pos.Y) + ", " + to_string(pos.Z) + ")";
		auto name = s ? catalog.find(s->role) : catalog.end();
		std::string status = s ? "Busy / " + caption(name == catalog.end() ? s->role : name->second) :
				generic ? "Free" : "Free / temporary";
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
		message = "App unavailable. Review installed tools in Terminal.";
		return;
	}
	auto &map = client->getEnv().getClientMap();
	const auto *def = map.getNodeDefManager();
	auto launch = [&](v3s16 pos, const std::string &node) {
		activate({pos, node, app});
		launcher_start = mode == Mode::Starting;
		if (!launcher_start && ready) {
			palette = true;
			message = "Cannot open another window. Close an app first.";
		}
	};
	if (!block_app.empty()) {
		// A stale picker must never replace a new occupant or launch on a changed block.
		const auto &block = blocks[block_cursor];
		auto *s = occupant(block.pos);
		if (block.node != def->get(map.getNode(block.pos)).name ||
				(s ? s->surface : 0) != block.surface || (s && s->socket)) {
			listBlocks(client, app);
			message = "Display changed. Choose a block again.";
		} else if (s) {
			openStation(*s);
		} else {
			launch(block.pos, block.node);
		}
		return;
	}
	if (!choose_block) {
		for (auto &s : stations) {
			if (s.role == app && s.visible && (s.surface || s.socket)) {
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
	label(0, picking ? "BlockyOS   /   Choose a block" :
			guide ? "BlockyOS   /   Keyboard shortcuts" : "BlockyOS   /   Applications", mint);
	label(0, to_string(total ? index+1 : 0) + " / " + to_string(total), gold, true);
	driver->draw2DRectangle({255, 73, 48, 31}, {x+8,y+line,x+width-8,y+2*line});
	if (picking) {
		auto name = catalog.find(block_app);
		label(1, "Open   " + caption(name == catalog.end() ? block_app : name->second), cream);
	} else {
		label(1, query.empty() ? "Type to search..." : query + "_", cream);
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
		label(2, picking ? "Place an App Block nearby or return to the desk." :
				"No matches. Backspace edits your search.", cream);
	if (picking) {
		const bool busy = total && blocks[index].surface;
		label(visible+2, !message.empty() ? message : busy ?
				"Enter   Focus occupant      Super+W   Close menu" :
				"Free screens return to their original role when closed.", mint);
		label(visible+3, busy || !total ? "Up / Down   Select      Esc   Back to results" :
				"Up / Down   Select      Enter   Open here      Esc   Back", gold);
		return;
	}
	label(visible+2, !message.empty() ? message : guide ?
			"Type to filter      Up / Down   Browse      Esc   Walk" :
			cursor < rows.size() && rows[cursor].app.rfind("agent", 0) == 0 ?
			"Agent can read files and run commands as you." :
			"Up / Down   Select      Enter   Open      Esc   Walk", mint);
	label(visible+3, guide ? "Tab   Search apps" :
			cursor < rows.size() && rows[cursor].settings ? "Tab   Keyboard shortcuts" :
			"Tab   Keyboard shortcuts      Shift+Enter   Choose block", gold);
}

void Workstation::promptClose(Station &station)
{
	if (!station.visible || !station.surface || !station.texture)
		return;
	resume_on_cancel = mode == Mode::Typing;
	leave();
	if (!ready || !station.surface)
		return;
	closing = &station;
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
		if (sendMessage(request.toStyledString()) && palette)
			message = "Close requested. Enter to check the app.";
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
	const int x = (sw-w)/2, y = (sh-line*7)/2;
	const video::SColor cream(255, 255, 245, 215), gold(255, 247, 195, 109);
	driver->draw2DRectangle({152, 13, 20, 16}, {0,0,sw,sh});
	panel(driver, {x-8,y-8,x+w+8,y+7*line+8}, {255, 54, 32, 23});
	auto label = [&](int row, const std::string &text, video::SColor color) {
		auto wide = utf8_to_wide(text);
		core::rect<s32> box(x+8, y+row*line, x+w-8, y+(row+1)*line);
		font->draw(wide.c_str(), box + v2s32(2,2), {255, 30, 16, 14}, true, true, &box);
		font->draw(wide.c_str(), box, color, true, true, &box);
	};
	const auto name = catalog.find(closing->role);
	const bool editor = closing->role == "editor";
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
				i == 1 ? (editor ? "[S]  Save all and close" : "[S]  Save in app") :
				(editor ? "[D]  Discard all edits" : "Request close");
		label(i+2, i == close_choice ? ">  " + action + "  <" : action, cream);
	}
	label(5, editor ? "New file?  Ctrl+[  then  :w name.txt  and Enter" :
			"Save in app returns you to its window.", gold);
	label(6, "Up / Down   Select     Enter   Confirm     Esc   Back", cream);
}
