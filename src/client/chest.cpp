// SPDX-License-Identifier: MIT
// Copyright (c) 2026 BlockyOS contributors

#include "workstation.h"
#include "chest_files.h"
#include "client.h"
#include "settings.h"
#include "gui/guiFormSpecMenu.h"
#include "gui/mainmenumanager.h"

namespace {
using namespace chest;
using std::string;
using std::to_string;

string display(const string &s, size_t limit = 0)
{
	auto text = utf8_to_wide(s);
	if (limit && text.size() > limit)
		text = text.substr(0, limit - 3) + L"...";
	string result = wide_to_utf8(text);
	str_formspec_escape(result);
	return result;
}

class ChestMenu final : public TextDest {
	static constexpr size_t rows = 7;
	FormspecFormSource &source;
	std::optional<Files> files;
	const string pin_key;
	string path = ".";
	string pinned = ".";
	string message;
	string filter;
	size_t offset = 0;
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

	// Store a local bookmark per seat config and position. Never interpret
	// the position as a path. Only open a bookmark after clicking Files.
	void bookmark(bool save)
	{
		if (g_settings_path.empty()) {
			message = "No session settings available.";
			return;
		}
		const auto config = g_settings_path + ".chests";
		Settings pins;
		pins.readConfigFile(config.c_str());
		if (save) {
			// The final slash preserves trailing spaces in folder names.
			if (!pins.set(pin_key, path + "/") || !pins.updateConfigFile(config.c_str())) {
				message = "Unable to save starting folder.";
				return;
			}
			pinned = path;
			message = "This chest will start here.";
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
		}
	}

	void reload()
	{
		selected.reset();
		preview.clear();
		string error = files->list(path, entries);
		if (!error.empty())
			message = error;
		if (!filter.empty()) {
			auto query = lowercase(filter);
			entries.erase(std::remove_if(entries.begin(), entries.end(), [&](const Entry &item) {
				return lowercase(item.name).find(query) == string::npos;
			}), entries.end());
		}
		if (offset >= entries.size())
			offset = 0;
	}

	void navigate(string dir)
	{
		path = std::move(dir);
		offset = 0;
		filter.clear();
		reload();
	}

	void select(const Entry &entry)
	{
		if (entry.folder() && (transfer || (selected && selected->name == entry.name))) {
			navigate(path + "/" + entry.name);
			return;
		}
		selected = entry;
		preview.clear();
		if (entry.folder() || transfer)
			return;
		message = files->readFile(path, entry, preview, 2048);
		if (!message.empty() || std::any_of(preview.begin(), preview.end(), [](unsigned char c) {
				return (c < 32 && c != '\n' && c != '\r' && c != '\t') || c == 127;
			}) || wide_to_utf8(utf8_to_wide(preview)) != preview)
			preview = "No text preview";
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
			message = (edit == Edit::Rename ? "Renamed   " : "Created   ") + name;
			edit = Edit::None;
			navigate(path);
		}
	}

	void paste()
	{
		const auto &item = transfer->entry;
		if (transfer->copy) {
			constexpr size_t max_size = 8 * 1024 * 1024;
			string data;
			if (item.info.st_size > static_cast<off_t>(max_size))
				message = "Copy supports files up to 8 MiB.";
			else
				message = files->readFile(transfer->from, item, data, max_size);
			if (message.empty() && data.size() != static_cast<size_t>(item.info.st_size))
				message = "File changed. Try again.";
			if (message.empty())
				message = files->create(path, item.name, &data);
		} else {
			message = files->move(transfer->from, item, path, item.name);
		}
		if (message.empty()) {
			message = (transfer->copy ? "Copied   " : "Moved   ") + item.name;
			transfer.reset();
			navigate(path);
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
				bookmark(false);
			}
			browsing = true;
			reload();
		} else if (!browsing) {
			return;
		} else if (fields.count("pin")) {
			bookmark(true);
		} else if (fields.count("home")) {
			navigate(".");
		} else if (fields.count("up")) {
			navigate(path.substr(0, path.rfind('/')));
		} else if (fields.count("refresh")) {
			reload();
		} else if (fields.count("find") || fields.count("key_enter_field")) {
			filter = fields.count("query") ? fields.at("query") : "";
			offset = 0;
			reload();
		} else if (fields.count("clear")) {
			navigate(path);
		} else if (fields.count("previous") && offset >= rows) {
			offset -= rows;
			selected.reset();
		} else if (fields.count("next") && offset + rows < entries.size()) {
			offset += rows;
			selected.reset();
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
		} else {
			for (size_t i = offset; i < std::min(entries.size(), offset + rows); ++i) {
				if (fields.count("row" + to_string(i))) {
					select(entries[i]);
					return;
				}
			}
		}
	}

	string editor() const
	{
		string title = edit == Edit::Folder ? "New folder" :
				edit == Edit::Note ? "New text file" : "Rename";
		string form = "label[0.7,2.3;" + title + "]"
				"field[0.7,2.95;13.6,0.95;filename;;" + display(name) + "]"
				"field_close_on_enter[filename;false]set_focus[filename;true]";
		if (edit == Edit::Note)
			form += "textarea[0.7,4.45;13.6,4.6;contents;Text;" + display(body) + "]";
		return form + "button[8.35,9.38;2.8,0.85;cancel;Cancel]"
				"style[save;bgcolor=#557F38]button[11.4,9.38;2.9,0.85;save;Save]";
	}

	string details() const
	{
		if (transfer)
			return "label[9.5,3.8;" + string(transfer->copy ? "Copy" : "Move") +
					" to this folder?]label[9.5,4.55;" + display(transfer->entry.name, 21) +
					"]label[9.5,5.6;Choose a destination.]"
					"style[paste;bgcolor=#557F38]button[9.5,6.25;4.8,0.9;paste;" +
					(transfer->copy ? "Copy here" : "Move here") +
					"]button[9.5,7.4;4.8,0.9;cancel;Cancel]";
		if (!selected)
			return string("label[9.5,3.85;Chest files]") +
					"label[9.5,4.7;Select a file to preview.]"
					"label[9.5,5.35;Click a folder twice to open.]"
					"label[9.5,6.55;Files stay on disk when]"
					"label[9.5,7.1;you pick up a chest.]" +
					(path == pinned ? "label[9.5,9.7;This is the start folder.]" :
					"button[9.5,9.35;4.8,0.85;pin;Set as start folder]");
		string form = "textarea[9.42,3.48;5,1.45;;;" + display(selected->name) + "]";
		if (selected->folder())
			form += "style[open;bgcolor=#557F38]button[9.5,5.15;4.8,0.9;open;Open folder]";
		else
			form += "label[9.5,5.05;" + to_string(selected->info.st_size) +
					" bytes   /   Preview]textarea[9.42,5.43;5,2.82;;;" +
					display(preview) + "]button[9.5,8.43;4.8,0.8;copy;Copy file]";
		return form + "button[9.5,9.46;2.4,0.8;rename;Rename]"
				"button[12.05,9.46;2.25,0.8;move;Move]";
	}

	string browser() const
	{
		string form = "button[0.5,1.35;1.8,0.78;home;Home]"
				"button[2.4,1.35;1.3,0.78;up;Up]"
				"button[3.8,1.35;2,0.78;refresh;Refresh]"
				"field[6.1,1.35;5,0.78;query;;" + display(filter) + "]"
				"field_close_on_enter[query;false]button[11.2,1.35;1.95,0.78;find;Find]"
				"button[13.25,1.35;1.25,0.78;clear;All]"
				"box[9.2,3.32;5.35,7.12;#112820]button[9.2,2.43;2.72,0.75;folder;+ Folder]"
				"button[12.04,2.43;2.5,0.75;note;+ Text file]";
		for (size_t i = offset; i < std::min(entries.size(), offset + rows); ++i) {
			auto &item = entries[i];
			auto id = "row" + to_string(i);
			auto y = to_string(3.32 + (i - offset) * 0.87);
			if (selected && selected->name == item.name)
				form += "style[" + id + ";bgcolor=#638C43]";
			form += "image[0.54," + y + ";0.76,0.76;blockyos_" +
					(item.folder() ? "folder" : "file") + ".png]"
					"button[1.45," + y + ";7.4,0.79;" + id + ";" +
					display(item.name, 26) + "]tooltip[" + id + ";" + display(item.name) + "]";
		}
		if (entries.empty())
			form += "label[0.65,4;No visible entries]";
		if (offset)
			form += "button[0.5,9.55;2,0.75;previous;Previous]";
		if (offset + rows < entries.size())
			form += "button[6.85,9.55;2,0.75;next;Next]";
		if (!entries.empty())
			form += "label[3.35,9.93;" + to_string(offset + 1) + " - " +
					to_string(std::min(entries.size(), offset + rows)) +
					" of " + to_string(entries.size()) + "]";
		return form + details();
	}

public:
	ChestMenu(FormspecFormSource &form, v3s16 pos) :
			source(form), pin_key("chest_" + to_string(pos.X) + "_" +
					to_string(pos.Y) + "_" + to_string(pos.Z))
	{
		m_formname = "blockyos:local_chest";
		draw();
	}

	void draw()
	{
		string form = "formspec_version[6]size[15,11.35]bgcolor[#193229;both;#10251C88]"
				"background[0,0;15,11.35;blockyos_chest_" +
				string(browsing ? "files" : "items") + ".png]"
				"style_type[button;bgcolor=#8D592F;textcolor=#FFF8E4]"
				"style_type[button:hovered;bgcolor=#78964E]"
				"style_type[label;textcolor=#FFF1D4]"
				"image[0.65,0.26;0.86,0.86;blockyos_chest_front.png]"
				"style_type[label;font=bold]label[1.8,0.72;Chest]style_type[label;font=normal]"
				"button_exit[12.05,0.28;2.45,0.82;close;Close   Esc]";
		if (edit == Edit::None)
			form += "style[" + string(browsing ? "files" : "items") + ";bgcolor=#557F38]"
					"button[5.25,0.28;2.15,0.82;items;Items]button[7.55,0.28;2.15,0.82;files;Files]";
		if (!browsing) {
			form += "listcolors[#847F75;#D6DFA1;#00000000;#271715;#FFF8E4]"
					"list[context;main;2,1.5;9,3;]"
					"style_type[label;font=bold]label[2,5.5;Inventory]"
					"style_type[label;font=normal]"
					"label[5.1,5.5;Shift+click or Shift+Enter moves a stack]"
					"label[2,10.85;Empty the chest before digging it up.]"
					"list[current_player;main;2,6;9,4;]listring[]";
		} else {
			auto dir = utf8_to_wide("Home" + path.substr(1));
			if (dir.size() > 34)
				dir = L"..." + dir.substr(dir.size() - 31);
			form += "label[0.55," + string(edit == Edit::None ? "2.8" : "1.52") +
					";" + display(wide_to_utf8(dir)) + "]";
			form += edit == Edit::None ? browser() : editor();
			form += "style_type[label;textcolor=#F4CB74]label[0.55,10.68;" +
					display(message.empty() ? "Local files   /   Hidden files and links are omitted" :
							message, 62) + "]";
		}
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
	InventoryLocation loc;
	loc.setNodeMeta(position);
	menu->setFormSpec(form->getForm(), loc);
	menu->enableDesktopNavigation();
	menu->drop();
}
