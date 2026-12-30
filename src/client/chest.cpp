// SPDX-License-Identifier: MIT
// Copyright (c) 2026 BlockyOS contributors

#include "workstation.h"
#include "chest_files.h"
#include "panel.h"
#include "client.h"
#include "settings.h"
#include "fontengine.h"
#include "gui/guiFormSpecMenu.h"
#include "gui/mainmenumanager.h"
#include <IGUIFont.h>
#include <IGUISkin.h>

namespace {
using namespace chest;
using std::string;
using std::to_string;

string display(string text)
{
	str_formspec_escape(text);
	return text;
}

string sizeText(off_t bytes)
{
	if (bytes < 1024)
		return to_string(bytes) + " B";
	const char *unit = "KB";
	double size = bytes / 1024.0;
	for (const char *next : {"MB", "GB", "TB"}) {
		if (size < 1024)
			break;
		size /= 1024;
		unit = next;
	}
	char text[32];
	snprintf(text, sizeof(text), size < 10 ? "%.1f %s" : "%.0f %s", size, unit);
	return text;
}

class ChestMenu final : public TextDest {
	// In form units. The same frame holds both tabs.
	static constexpr float width = 13, height = 10.9f;
	FormspecFormSource &source;
	GUIFormSpecMenu *menu = nullptr;
	gui::IGUIEnvironment *env = nullptr;
	std::optional<Files> files;
	const string pin_key;
	string path = ".";
	string pinned = ".";
	string message;
	string filter;
	std::vector<Entry> entries;
	std::optional<Entry> selected;
	struct Transfer {
		string from;
		Entry entry;
		bool copy;
	};
	std::optional<Transfer> transfer;
	enum class Edit { None, Folder, Note, Rename };
	Edit edit = Edit::None;
	string name, body, preview;
	bool browsing = false;
	// A new table name drops the scroll position of the last folder.
	unsigned listing = 0;
	bool focus_list = false;

	// Store a local bookmark per seat config and position. Never interpret
	// the position as a path. Only open a bookmark after clicking Files.
	void bookmark(const string *save)
	{
		if (g_settings_path.empty()) {
			message = "The start folder could not be saved.";
			return;
		}
		const auto config = g_settings_path + ".chests";
		Settings pins;
		pins.readConfigFile(config.c_str());
		if (save) {
			// The final slash preserves trailing spaces in folder names.
			if (!pins.set(pin_key, *save + "/") || !pins.updateConfigFile(config.c_str())) {
				message = "The start folder could not be saved.";
				return;
			}
			pinned = *save;
		} else {
			string value;
			if (!pins.getNoEx(pin_key, value) || value.size() < 2 ||
					value.compare(0, 2, "./") || value.back() != '/')
				return;
			for (size_t i = 2; i < value.size();) {
				const size_t end = value.find('/', i);
				if (!validName(value.substr(i, end - i)))
					return;
				i = end + 1;
			}
			path = pinned = value.substr(0, value.size() - 1);
			if (!files->list(path, entries).empty()) {
				message = "The start folder is gone. Showing Home.";
				path = ".";
			}
		}
	}

	void reload()
	{
		selected.reset();
		preview.clear();
		listing++;
		focus_list = true;
		string error = files->list(path, entries);
		if (!error.empty())
			message = error;
		if (!filter.empty()) {
			auto query = lowercase(filter);
			entries.erase(std::remove_if(entries.begin(), entries.end(), [&](const Entry &item) {
				return lowercase(item.name).find(query) == string::npos;
			}), entries.end());
		}
	}

	void navigate(string dir)
	{
		path = std::move(dir);
		filter.clear();
		reload();
	}

	void select(const Entry &entry)
	{
		selected = entry;
		preview.clear();
		if (entry.folder())
			return;
		message = files->readFile(path, entry, preview, 2048);
		if (!message.empty() || std::any_of(preview.begin(), preview.end(), [](unsigned char c) {
				return (c < 32 && c != '\n' && c != '\r' && c != '\t') || c == 127;
			}) || wide_to_utf8(utf8_to_wide(preview)) != preview)
			preview = "No preview";
		if (!message.empty())
			reload(); // The list is out of date.
	}

	// Another program may have replaced the item since it was selected.
	bool unchanged(const string &dir, const Entry &entry) const
	{
		std::vector<Entry> now;
		files->list(dir, now);
		return std::any_of(now.begin(), now.end(), [&](const Entry &item) {
			return item.name == entry.name && Files::matches(entry, item.info);
		});
	}

	void submit(const StringMap &fields)
	{
		if (fields.count("filename"))
			name = fields.at("filename");
		if (fields.count("contents"))
			body = fields.at("contents");
		if (edit == Edit::Rename)
			message = files->move(path, *selected, path, name);
		else
			message = files->create(path, name, edit == Edit::Note ? &body : nullptr);
		if (message.empty()) {
			message = (edit == Edit::Rename ? "Renamed to " : "Created ") + name + ".";
			edit = Edit::None;
			navigate(path);
		} else if (edit == Edit::Rename && !unchanged(path, *selected)) {
			edit = Edit::None;
			reload();
		}
	}

	void paste()
	{
		const auto &item = transfer->entry;
		if (transfer->copy) {
			constexpr size_t max_size = 8 * 1024 * 1024;
			string data;
			if (item.info.st_size > static_cast<off_t>(max_size))
				message = "Files over 8 MB can't be copied here.";
			else
				message = files->readFile(transfer->from, item, data, max_size);
			if (message.empty() && data.size() != static_cast<size_t>(item.info.st_size))
				message = "This file changed. Try again.";
			if (message.empty())
				message = files->create(path, item.name, &data);
		} else {
			message = files->move(transfer->from, item, path, item.name);
		}
		if (message.empty()) {
			message = (transfer->copy ? "Copied " : "Moved ") + item.name + ".";
			transfer.reset();
			navigate(path);
		} else if (!unchanged(transfer->from, item)) {
			transfer.reset();
			reload();
		}
	}

	void action(const StringMap &fields)
	{
		message.clear();
		if (edit != Edit::None) {
			if (fields.count("cancel"))
				edit = Edit::None;
			else if (fields.count("save"))
				submit(fields);
			return;
		}
		if (fields.count("items")) {
			browsing = false;
			transfer.reset();
		} else if (fields.count("files")) {
			if (!files) {
				files.emplace();
				bookmark(nullptr);
			}
			transfer.reset();
			browsing = true;
			reload();
		} else if (!browsing) {
			return;
		} else if (fields.count("pin")) {
			const string home = ".";
			bookmark(path == pinned ? &home : &path);
		} else if (fields.count("home")) {
			navigate(".");
		} else if (fields.count("up") && path != ".") {
			navigate(path.substr(0, path.rfind('/')));
		} else if (fields.count("clear")) {
			filter.clear();
			reload();
		} else if (fields.count("key_enter_field")) {
			filter = fields.count("query") ? fields.at("query") : "";
			reload();
		} else if (fields.count("cancel")) {
			transfer.reset();
		} else if (transfer && fields.count("paste")) {
			paste();
		} else if (fields.count("folder") || fields.count("note")) {
			edit = fields.count("folder") ? Edit::Folder : Edit::Note;
			name.clear();
			body.clear();
		} else if (selected && fields.count("rename")) {
			edit = Edit::Rename;
			name = selected->name;
		} else if (selected && (fields.count("move") || fields.count("copy"))) {
			transfer = Transfer{path, *selected, fields.count("copy") != 0};
			selected.reset();
		} else if (selected && selected->folder() && fields.count("open")) {
			navigate(path + "/" + selected->name);
		} else if (fields.count(listName())) {
			const TableEvent event(fields.at(listName()));
			if (!event.row || event.row > entries.size())
				return;
			const Entry entry = entries[event.row - 1];
			if (event.activated && entry.folder())
				navigate(path + "/" + entry.name);
			else
				select(entry);
		}
	}

	string listName() const { return "list" + to_string(listing); }

	// Shorten by measured width, because the font and the form scale separately.
	static string fit(const string &text, float space, bool keep_end = false)
	{
		auto *font = g_fontengine->getFont();
		auto wide = utf8_to_wide(text);
		if (font->getDimension(wide.c_str()).Width <= space)
			return text;
		while (!wide.empty()) {
			wide.erase(keep_end ? 0 : wide.size() - 1, 1);
			const auto shorter = keep_end ? L"..." + wide : wide + L"...";
			if (font->getDimension(shorter.c_str()).Width <= space)
				return wide_to_utf8(shorter);
		}
		return "";
	}

	float unit() const
	{
		return menu ? menu->getAbsolutePosition().getWidth() / width : 50;
	}

	static string slots(float x, float y, int rows)
	{
		string form;
		for (int i = 0; i < rows * 9; i++)
			form += "image[" + to_string(x + i % 9 * 1.15f) + "," + to_string(y + i / 9 * 1.15f) +
					";1.15,1.15;blockyos_slot.png]";
		return form;
	}

	static string items()
	{
		return slots(1.33, 1.5, 3) + slots(1.33, 5.65, 3) + slots(1.33, 9.3, 1) +
				"style_type[list;size=0.95;spacing=0.2]"
				"list[context;main;1.43,1.6;9,3;]"
				"label[1.35,5.33;Inventory]"
				"list[current_player;main;1.43,5.75;9,3;9]"
				"list[current_player;main;1.43,9.4;9,1;]"
				"listring[context;main]listring[current_player;main]";
	}

	string editor() const
	{
		const string title = edit == Edit::Folder ? "New folder" :
				edit == Edit::Note ? "New file" : "Rename " + selected->name;
		string form = "style_type[label;font=bold]label[0.5,2.75;" +
				display(fit(title, 11 * unit())) + "]style_type[label;font=normal]"
				"box[0.5,3.2;12,0.8;]style[filename;border=false]"
				"set_focus[filename;true]"
				"field[0.65,3.2;11.7,0.8;filename;;" + display(name) + "]"
				"field_close_on_enter[filename;false]";
		if (edit == Edit::Note)
			form += "style_type[box;colors=#FFF2CB;bordercolors=#847F75,#FFF5DD,#FFF5DD,#847F75]box[0.5,4.25;12,5;]style[contents;border=false;textcolor=#3A2318;font=mono]"
					"textarea[0.65,4.35;11.75,4.8;contents;;" + display(body) + "]";
		const string y = edit == Edit::Note ? "9.6" : "4.35";
		return form + goButton("save") + "button[0.5," + y + ";2,0.8;save;" +
				(edit == Edit::Rename ? "Rename" : "Create") + "]"
				"button[2.65," + y + ";2,0.8;cancel;Cancel]";
	}

	string details() const
	{
		auto heading = [&](const string &text, const string &full) {
			return "style_type[label;font=bold]label[8.55,2.7;" + display(fit(text, 3.8f * unit())) +
					"]style_type[label;font=normal]tooltip[8.55,2.4;3.95,0.6;" + display(full) + "]";
		};
		if (transfer) {
			const string &item = transfer->entry.name;
			return heading(item, item) + goButton("paste") + "button[8.55,3.3;3.95,0.8;paste;" +
					(transfer->copy ? "Copy here" : "Move here") +
					"]button[8.55,4.3;3.95,0.8;cancel;Cancel]";
		}
		if (!selected)
			return "";
		string form = heading(selected->name, selected->name);
		if (selected->folder())
			return form + "label[8.55,3.2;Folder]" + goButton("open") +
					"button[8.55,3.7;3.95,0.8;open;Open]button[8.55,8.35;1.85,0.8;rename;Rename]"
					"button[10.6,8.35;1.9,0.8;move;Move]";
		return form + "label[8.55,3.2;" + sizeText(selected->info.st_size) + "]"
				"style_type[box;colors=#FFF2CB;bordercolors=#847F75,#FFF5DD,#FFF5DD,#847F75]"
				"box[8.55,3.6;3.95,4.5;]"
				"style_type[textarea;border=false;textcolor=#3A2318;font=mono;font_size=*0.9]"
				"textarea[8.68,3.7;3.75,4.3;;;" + display(preview) + "]"
				"button[8.55,8.35;1.5,0.8;rename;Rename]"
				"button[10.15,8.35;1.1,0.8;move;Move]button[11.35,8.35;1.15,0.8;copy;Copy]";
	}

	string browser() const
	{
		// Home is the first crumb. Keep the end of a long path in view.
		const string trail = path.size() > 2 ? path.substr(2) : "";
		string crumbs;
		for (char c : trail)
			crumbs += c == '/' ? string(" › ") : string(1, c);
		const bool home = path == ".";
		string form = string("image_button[0.5,1.5;0.8,0.8;blockyos_up.png") +
				(home ? "^\\[opacity:90" : "") + ";up;]tooltip[up;Up]"
				"box[1.45,1.5;6.9,0.8;]"
				+ bareButton("home") + bareButton("pin") + bareButton("clear") +
				"style[home;font=bold]button[1.5,1.5;1.2,0.8;home;Home]"
				"style_type[label;textcolor=#FFF8E4]label[2.7,1.9;" +
				display(home ? "" : fit("› " + crumbs, 4.6f * unit(), true)) + "]"
				"image_button[7.62,1.6;0.6,0.6;blockyos_pin.png" +
				(path == pinned ? "" : "^\\[opacity:90") + ";pin;;false;false]tooltip[pin;" +
				(path == pinned ? "This chest opens here" : "Open this chest here") + "]"
				"box[8.55,1.5;3.95,0.8;]image[8.68,1.65;0.5,0.5;blockyos_search.png]"
				"style[query;border=false]field[9.25,1.5;2.5,0.8;query;;" + display(filter) + "]"
				"field_close_on_enter[query;false]style_type[label;textcolor=#3A2318]";
		if (!filter.empty())
			form += "image_button[11.8,1.65;0.5,0.5;blockyos_close.png;clear;;false;false]"
					"tooltip[clear;Clear search]";
		form += "box[0.5,2.5;7.85,6.65;]";
		if (entries.empty()) {
			form += string("style_type[label;textcolor=#FFF8E4]label[0.85,2.95;") +
					(filter.empty() ? "Empty folder" : "No matches") +
					"]style_type[label;textcolor=#3A2318]";
		} else {
			// Columns are measured in ems. Fill the row up to the scroll bar.
			auto *font = g_fontengine->getFont();
			const float em = font->getDimension(L"M").Width;
			unsigned size = 0;
			for (auto &item : entries)
				if (!item.folder())
					size = std::max(size, font->getDimension(
							utf8_to_wide(sizeText(item.info.st_size)).c_str()).Width);
			const float space = 7.75f * unit() - size - em * 5 -
					env->getSkin()->getSize(gui::EGDS_SCROLLBAR_SIZE);
			if (focus_list)
				form += "set_focus[" + listName() + ";true]";
			form += "tablecolumns[image,padding=0.6,width=1.5,1=blockyos_folder.png,2=blockyos_file.png;"
					"text,padding=0.6,width=" + to_string(space / em) + ";"
					"text,align=right]"
					"table[0.55,2.55;7.75,6.55;" + listName() + ";";
			for (auto &item : entries)
				form += string(&item == &entries[0] ? "" : ",") + (item.folder() ? "1," : "2,") +
						display(fit(item.name, space)) + "," +
						(item.folder() ? "" : sizeText(item.info.st_size));
			form += "]";
		}
		return form + details() + "button[0.5,9.6;2.2,0.8;folder;New folder]"
				"button[2.85,9.6;1.8,0.8;note;New file]";
	}

public:
	ChestMenu(FormspecFormSource &form, v3s16 pos) :
			source(form), pin_key("chest_" + to_string(pos.X) + "_" +
					to_string(pos.Y) + "_" + to_string(pos.Z))
	{
		m_formname = "blockyos:local_chest";
		draw();
	}

	void attach(GUIFormSpecMenu *form, gui::IGUIEnvironment *gui)
	{
		menu = form;
		env = gui;
	}

	void draw()
	{
		const string tab = browsing ? "files" : "items";
		string form = "formspec_version[6]size[" + to_string(width) + "," + to_string(height) + "]" +
				PANEL_STYLE + goButton(tab) + bareButton("close") + "set_focus[" + tab + "]"
				"button[0.5,0.45;1.6,0.8;items;Items]"
#ifdef __linux__
				"button[2.25,0.45;1.6,0.8;files;Files]"
#endif
				"image_button_exit[11.75,0.45;0.75,0.75;blockyos_close.png;close;;true;false]";
		if (!browsing)
			form += items();
		else if (edit != Edit::None)
			form += editor();
		else
			form += browser();
		if (browsing && !message.empty()) {
			const bool editing = edit != Edit::None;
			form += string("label[") + (!editing || edit == Edit::Note ? "4.9,10;" : "0.5,5.6;") +
					display(fit(message, 7.5f * unit())) + "]";
		}
		focus_list = false;
		source.setForm(form);
	}

	void gotText(const StringMap &fields) override
	{
		if (fields.count("quit"))
			return;
		action(fields);
		draw();
	}
};
} // namespace

void Workstation::showChest(Client *client, v3s16 position)
{
	// This menu has no server callback, formspec prepend or shared source.
	// Only ordinary inventory moves go to the local game server.
	GUIFormSpecMenu *menu = nullptr;
	auto *form = new FormspecFormSource("");
	auto *handler = new ChestMenu(*form, position);
	GUIFormSpecMenu::create(menu, client, device->getGUIEnvironment(), form, handler,
			"", client->getSoundManager());
	handler->attach(menu, device->getGUIEnvironment());
	InventoryLocation loc;
	loc.setNodeMeta(position);
	menu->setFormSpec(form->getForm(), loc);
	menu->enableDesktopNavigation();
	menu->drop();
}
