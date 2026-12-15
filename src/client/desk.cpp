// SPDX-License-Identifier: MIT
// Copyright (c) 2026 BlockyOS contributors

#include "workstation.h"
#include "client.h"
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
		auto size = s.texture->getSize();
		const float scale = std::min(1.f, std::min(float(cw - 26) / size.Width,
				float(ch - bar - 20) / size.Height));
		if (scale <= 0)
			continue;
		const int w = size.Width * scale, h = size.Height * scale;
		const int x = 10 + (i % cols) * cw + (cw - w) / 2;
		const int y = 10 + (i / cols) * ch + (ch - h + bar) / 2;
		const bool current = &s == selected;
		driver->draw2DRectangle(ink, {x-7, y-bar-7, x+w+7, y+h+7});
		driver->draw2DRectangle(current ? gold : video::SColor(255, 120, 83, 57),
				{x-5, y-bar-5, x+w+5, y+h+5});
		driver->draw2DRectangle(video::SColor(255, 47, 36, 28),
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
			L"F6  Swap     F7  Next     F8  Solo     F9  Resize     Esc  Walk" :
			L"F6  Swap     F7  Next     F8  Tile     F9  Resize     Esc  Walk";
	const int r = std::min(sw / 2, (int)font->getDimension(hint).Width / 2 + 18);
	const core::rect<s32> help(sw/2-r, sh-bar-8, sw/2+r, sh-8);
	driver->draw2DRectangle(video::SColor(246, 25, 50, 41), help);
	font->draw(hint, help, cream, true, true, &help);
}
