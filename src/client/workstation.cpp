// SPDX-License-Identifier: MIT
// Copyright (c) 2026 BlockyOS contributors

#include "workstation.h"
#include "bots.h"
#include "bridge_reader.h"
#include "client.h"
#include "clientmap.h"
#include "fontengine.h"
#include "filesys.h"
#include "porting.h"
#ifdef BLOCKYOS_RIG_STATE
#include "localplayer.h"
#endif
#include "inputhandler.h"
#include "keycode.h"
#include "gui/guiFormSpecMenu.h"
#include "gui/mainmenumanager.h"
#include "util/string.h"
#include "nodedef.h"
#include "util/pointedthing.h"
#include "client/content_cao.h"
#include "log.h"
#include <IVideoDriver.h>
#include <IGUIFont.h>
#include <json/json.h>
#include "evdev_codes.h"
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libkern/OSByteOrder.h>
#define htole32 OSSwapHostToLittleInt32
#define le32toh OSSwapLittleToHostInt32
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#include <cstring>
#include <memory>
#include <sstream>

namespace {
bool samePerson(int fd)
{
#ifdef __APPLE__
	uid_t uid;
	gid_t gid;
	return !getpeereid(fd, &uid, &gid) && uid == geteuid();
#else
	ucred peer{};
	socklen_t size = sizeof(peer);
	return !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) && peer.uid == geteuid();
#endif
}

int openSocket()
{
#ifdef __APPLE__
	const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	// The default buffers hold 8 KB, and a panel is several megabytes.
	const int on = 1, in = 4 * 1024 * 1024, out = 256 * 1024;
	setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &in, sizeof(in));
	setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &out, sizeof(out));
	if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on)) ||
			fcntl(fd, F_SETFD, FD_CLOEXEC) || fcntl(fd, F_SETFL, O_NONBLOCK)) {
		close(fd);
		return -1;
	}
	return fd;
#else
	return socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
#endif
}

int connectLocal(const char *name)
{
	const char *dir = getenv("XDG_RUNTIME_DIR");
	if (!dir || *dir != '/' || geteuid() == 0)
		return -1;
	sockaddr_un addr{};
	addr.sun_family = AF_UNIX;
	const std::string path = std::string(dir) + "/blockyos/" + name;
	if (path.size() >= sizeof(addr.sun_path))
		return -1;
	memcpy(addr.sun_path, path.c_str(), path.size() + 1);
	const int fd = openSocket();
	if (fd < 0)
		return -1;
	if (connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) || !samePerson(fd)) {
		close(fd);
		return -1;
	}
	return fd;
}

u32 readLE(const char *bytes)
{
	u32 value;
	memcpy(&value, bytes, sizeof(value));
	return le32toh(value);
}
}

// CIrrDeviceSDL supplies USB HID scancodes. Preserve physical keys, including
// both Shifts, instead of guessing modifiers from translated characters.
int evdev(u32 scan)
{
	static constexpr int codes[] = {
		KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I,
		KEY_J, KEY_K, KEY_L, KEY_M, KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R,
		KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z,
		KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9, KEY_0,
		KEY_ENTER, KEY_ESC, KEY_BACKSPACE, KEY_TAB, KEY_SPACE, KEY_MINUS,
		KEY_EQUAL, KEY_LEFTBRACE, KEY_RIGHTBRACE, KEY_BACKSLASH, KEY_102ND,
		KEY_SEMICOLON, KEY_APOSTROPHE, KEY_GRAVE, KEY_COMMA, KEY_DOT, KEY_SLASH,
		KEY_CAPSLOCK, KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6, KEY_F7,
		KEY_F8, KEY_F9, KEY_F10, KEY_F11, KEY_F12, KEY_SYSRQ, KEY_SCROLLLOCK,
		KEY_PAUSE, KEY_INSERT, KEY_HOME, KEY_PAGEUP, KEY_DELETE, KEY_END,
		KEY_PAGEDOWN, KEY_RIGHT, KEY_LEFT, KEY_DOWN, KEY_UP,
	};
	static constexpr int modifiers[] = {KEY_LEFTCTRL, KEY_LEFTSHIFT, KEY_LEFTALT,
		KEY_LEFTMETA, KEY_RIGHTCTRL, KEY_RIGHTSHIFT, KEY_RIGHTALT, KEY_RIGHTMETA};
	if (scan >= 224 && scan < 232)
		return modifiers[scan - 224];
	return scan >= 4 && scan - 4 < std::size(codes) ? codes[scan - 4] : 0;
}

std::string compact(const Json::Value &value, bool utf8)
{
	Json::StreamWriterBuilder builder;
	builder["indentation"] = "";
	builder["emitUTF8"] = utf8;
	return Json::writeString(builder, value);
}

Workstation::Workstation(IrrlichtDevice *device, InputHandler *input, Client *client) :
	device(device), previous(device->getEventReceiver()), input(input),
	driver(device->getVideoDriver()), game(client)
{
	device->setEventReceiver(this);
	const char *mode = getenv("BLOCKYOS_BOTS");
	if (mode && !strcmp(mode, "1"))
		bots = std::make_unique<Bots>(*this);
}

Workstation::~Workstation()
{
	device->setEventReceiver(previous);
	disconnect();
}

void Workstation::resetSurface(Station &station)
{
	character(station, false);
	actions.erase(station.surface);
	if (station.texture)
		driver->removeTexture(station.texture);
	station.texture = nullptr;
	if (closing == &station)
		closing = nullptr;
	station.save_requested = false;
	station.surface = 0;
	station.agent_primary = false;
	// Extra windows borrow the fixed display's socket and node checks.
	if (&station != &stations[0] && &station != &stations[1])
		station.socket = nullptr;
	station.lost = false;
	station.opening = {};
	station.layout_size = v2s32(0, 0);
	if (selected == &station) {
		selected = nullptr;
		mode = Mode::Walking;
	}
}

void Workstation::disconnect()
{
	if (fd >= 0) {
		reader.reset();
		close(fd);
		fd = -1;
		actionstream << "BlockyOS bridge disconnected" << std::endl;
	}
	for (auto &station : stations) {
		// An app that was still starting may outlive this connection.
		const auto opening = station.opening;
		resetSurface(station);
		station.opening = opening;
	}
#ifdef BLOCKYOS_AGENT_APPS
	app_access = app_active = app_busy = false;
	waiting.clear();
	permission.reset();
	grants.clear();
#endif
	if (bots) {
		bots->reset();
		// Nobody is left to hear how these end.
		for (const auto &[surface, action] : actions) {
			Json::Value msg;
			msg["type"] = "agent_cancel";
			msg["surface"] = surface;
			msg["request"] = Json::Value::UInt64(action.request);
			game->sendInventoryFields("blockyos:agent", {{"json", compact(msg)}});
		}
		actions.clear();
		outbox.clear();
	}
	unplaced.clear();
	ready = synced = agents = false;
	right_click = {};
	palette = super = launcher_start = false;
	block_app.clear();
	pending_app.clear();
	catalog.clear();
	choice.reset();
	tiled = false;
	received = 0;
	buffer.clear();
	deadline = Clock::now() + std::chrono::seconds(1);
}

bool Workstation::sendMessage(const std::string &json)
{
	u32 prefix[] = {htole32(static_cast<u32>(json.size())), 0};
	std::string bytes(reinterpret_cast<char *>(prefix), sizeof(prefix));
	bytes += json;
	if (bots) {
		// Its host may be busy for a moment, and the queue loses nothing.
		if (fd < 0)
			return false;
		outbox += bytes;
		return flush();
	}
	// Fail closed on backpressure, including partial sends. Disconnecting
	// releases the seat even if the dropped message was a key-up.
	if (send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL) != (ssize_t)bytes.size()) {
		disconnect();
		return false;
	}
	return true;
}

bool Workstation::flush()
{
	while (!outbox.empty()) {
		const ssize_t sent = send(fd, outbox.data(), outbox.size(), MSG_NOSIGNAL);
		if (sent < 0 && errno == EINTR)
			continue;
		if (sent < 0 && (errno == EAGAIN || errno == ENOBUFS) && outbox.size() <= 1024 * 1024)
			return true;
		if (sent <= 0) {
			disconnect();
			return false;
		}
		outbox.erase(0, sent);
	}
	return true;
}

void Workstation::leave()
{
	if (mode != Mode::Walking) {
		if (selected)
			selected->save_requested = false;
		mode = Mode::Walking;
		selected = nullptr;
		sendMessage(R"({"type":"focus","surface":null})");
		input->clear();
	}
}

void Workstation::focus()
{
	cursor_x = cursor_y = -1;
	// Starting foot and waiting for the seat are separate operations. A
	// slow first frame must not consume the focus confirmation timeout.
	deadline = Clock::now() + std::chrono::seconds(8);
	mode = Mode::Pending;
	sendMessage(R"({"type":"focus","surface":)" + std::to_string(selected->surface) +
			R"(,"request":)" + std::to_string(++focus_request) + "}");
}

void Workstation::openStation(Station &station)
{
	input->clear();
	super = false;
	selected = &station;
	if (station.texture) {
		focus();
		return;
	}
	deadline = Clock::now() + std::chrono::seconds(8);
	mode = Mode::Starting;
	if (!station.surface && station.socket) {
		int request = connectLocal(station.socket);
		if (request < 0)
			leave();
		else
			close(request);
	}
}

bool Workstation::OnEvent(const SEvent &event)
{
	if (bots)
		return bots->onEvent(event) || previous->OnEvent(event);
	if (event.EventType == EET_KEY_INPUT_EVENT) {
		const u32 key = event.KeyInput.SystemKeyCode;
		const bool ignored = menu_keys.count(key);
		if (event.KeyInput.PressedDown) {
			held_keys.insert(key);
		} else {
			held_keys.erase(key);
			menu_keys.erase(key);
		}
#ifdef BLOCKYOS_AGENT_APPS
		// Menu keys suppress repeats, but a release must still end a hold.
		if (permission && !permission->mouse && !event.KeyInput.PressedDown &&
				evdev(key) == KEY_ENTER)
			permission->holding = {};
		if (app_access && event.KeyInput.PressedDown && evdev(key) == KEY_ESC &&
				(held_keys.count(227) || held_keys.count(231))) {
			sendMessage(R"({"type":"app_stop","agent":null})");
			menu_keys.insert(key);
			return true;
		}
#endif
		if (ignored)
			return true;
	}
#ifdef BLOCKYOS_AGENT_APPS
	const auto previous_buttons = mouse_buttons;
	if (event.EventType == EET_MOUSE_INPUT_EVENT)
		mouse_buttons = event.MouseInput.ButtonStates;
	if (permission) {
		auto &p = *permission;
		const auto now = Clock::now();
		if (event.EventType == EET_KEY_INPUT_EVENT && event.KeyInput.PressedDown) {
			const auto key = event.KeyInput.SystemKeyCode;
			menu_keys.insert(key);
			const int code = evdev(key);
			p.holding = {};
			p.mouse = false;
			if (!active || !device->isWindowFocused() || isMenuActive() || code == KEY_ESC)
				answerPermission(false);
			else if (code == KEY_UP || code == KEY_DOWN)
				p.allow = std::clamp(p.allow + (code == KEY_DOWN ? 1 : -1), 0, p.own ? 2 : 1);
			else if (code == KEY_ENTER) {
				if (!p.allow)
					answerPermission(false);
				else if (p.ready(now)) {
					p.held = {};
					p.holding = now;
				}
			} else {
				p.restart(now);
			}
		} else if (event.EventType == EET_MOUSE_INPUT_EVENT && p.visible != Clock::time_point{}) {
			const auto &mouse = event.MouseInput;
			const v2s32 pos(mouse.X, mouse.Y);
			const int option = p.allow_box.isPointInside(pos) ? 1 :
					p.own && p.always_box.isPointInside(pos) ? 2 : 0;
			const bool over = option != 0;
			p.over_allow = option;
			if (mouse.Event <= EMIE_XMOUSE_PRESSED_DOWN) {
				if (!previous_buttons && mouse.Event == EMIE_LMOUSE_PRESSED_DOWN &&
						p.cancel_box.isPointInside(pos)) {
					if (now - p.visible >= std::chrono::milliseconds(300))
						answerPermission(false);
				} else if (!previous_buttons && mouse.Event == EMIE_LMOUSE_PRESSED_DOWN &&
						over && p.entered == option && p.ready(now)) {
					p.allow = option;
					p.mouse = true;
					p.held = {};
					p.holding = now;
				} else if (!over || !p.ready(now) || p.entered) {
					p.restart(now);
				}
			} else {
				if (p.mouse && (option != p.allow || mouse.Event == EMIE_LMOUSE_LEFT_UP))
					p.holding = {};
				if (mouse.Event == EMIE_MOUSE_MOVED && !mouse_buttons) {
					const bool crossed = p.last_move >= 0 && p.last_move != option;
					p.entered = p.ready(now) && (crossed || p.entered == option) ? option : 0;
					p.last_move = option;
				}
			}
		}
		if (event.EventType == EET_KEY_INPUT_EVENT || event.EventType == EET_MOUSE_INPUT_EVENT ||
				event.EventType == EET_STRING_INPUT_EVENT)
			return true;
	}
#endif
	if (!ready || !active || !device->isWindowFocused() || isMenuActive())
		return previous->OnEvent(event);
	if (mode == Mode::Walking) {
		const bool keyboard = event.EventType == EET_KEY_INPUT_EVENT;
		const int code = keyboard ? evdev(event.KeyInput.SystemKeyCode) : 0;
		if (keyboard && shortcut(event, code))
			return true;
		const bool mouse = event.EventType == EET_MOUSE_INPUT_EVENT;
		if ((closing || palette) && (mouse || event.EventType == EET_STRING_INPUT_EVENT))
			return true;
		const bool use = (mouse && event.MouseInput.Event == EMIE_RMOUSE_PRESSED_DOWN) ||
				(keyboard && event.KeyInput.PressedDown && (code == KEY_ENTER ||
				keySettingHasMatch("keymap_place", KeyPress(event.KeyInput))));
		if (use && (chest || (screen && !targeted)))
			menu_keys = held_keys;
		if (chest && use) {
			open_chest = true;
			input->clear();
			return true;
		}
		if (targeted && use) {
			openStation(*targeted);
			return true;
		}
		if (screen && use) {
			pick_app = true;
			input->clear();
			return true;
		}
		// Enter also talks to a character, as it opens an app.
		if (talk_target && keyboard && code == KEY_ENTER && event.KeyInput.PressedDown) {
			use_character = true;
			return true;
		}
		if (targeted && targeted->surface && super && code == KEY_W &&
				event.KeyInput.PressedDown) {
			promptClose(*targeted);
			return true;
		}
	}
	if (mode == Mode::Walking)
		return previous->OnEvent(event);
	if (event.EventType == EET_MOUSE_INPUT_EVENT || event.EventType == EET_STRING_INPUT_EVENT)
		return true;
	if (event.EventType != EET_KEY_INPUT_EVENT)
		return previous->OnEvent(event);

	const int code = evdev(event.KeyInput.SystemKeyCode);
	const bool down = event.KeyInput.PressedDown;
	if (code == KEY_ESC) {
		if (down) {
#ifdef BLOCKYOS_AGENT_APPS
			if (app_access)
				menu_keys.insert(event.KeyInput.SystemKeyCode);
#endif
			launcher_start = false;
			leave();
		}
	} else if (mode == Mode::Typing && code >= KEY_F6 && code <= KEY_F8) {
		if (down)
			arrange(code);
	} else if (mode == Mode::Typing && code == KEY_F10) {
		if (down)
			promptClose(*selected);
	} else if (mode == Mode::Typing && code == KEY_F9) {
		if (down) {
			std::string size = selected->texture->getSize().Width == 800 ?
					R"("width":640,"height":400)" : R"("width":800,"height":480)";
			sendMessage(R"({"type":"resize","surface":)" + std::to_string(selected->surface) +
					"," + size + "}");
		}
	} else if (mode == Mode::Typing && code) {
		sendMessage(R"({"type":"key","keycode":)" + std::to_string(code) +
				R"(,"state":")" + (down ? "pressed" : "released") + "\"}");
	}
	return true;
}

void Workstation::step(bool enabled)
{
	active = enabled && device->isWindowActive() && device->isWindowFocused();
	if (fd < 0) {
		if (Clock::now() < deadline)
			return;
		fd = connectLocal("bridge-0.sock");
		deadline = Clock::now() + std::chrono::seconds(1);
#ifdef BLOCKYOS_AGENT_APPS
		const char *hello = R"({"type":"hello","version":3})";
#else
		const char *hello = R"({"type":"hello","version":2})";
#endif
		if (fd < 0 || !sendMessage(bots ? R"({"type":"hello","version":4})" : hello))
			return;
		if (bots)
			reader = std::make_unique<BridgeReader>(fd);
	}
	if (bots) {
		if (flush() && !receive())
			disconnect();
		bots->step(enabled);
		return;
	}
#ifdef BLOCKYOS_AGENT_APPS
	const bool busy = busyForPermission();
	if (app_access && (app_active != active || app_busy != busy)) {
		app_active = active;
		app_busy = busy;
		if (!active)
			permission.reset();
		sendMessage(!active ? R"({"type":"app_session","active":false})" :
				busy ? R"({"type":"app_session","active":true,"busy":true})" :
				R"({"type":"app_session","active":true})");
	}
#endif
	if (!active) {
		closing = nullptr;
		super = palette = launcher_start = false;
		block_app.clear();
		pending_app.clear();
		leave();
	}
	if (fd >= 0 && !receive())
		disconnect();
	// Prefer an acknowledgement already waiting on a slow rendering tick.
	if ((mode == Mode::Starting || mode == Mode::Pending) && Clock::now() >= deadline) {
		leave();
		if (launcher_start && active && ready) {
			palette = true;
			message = "The app did not open. Try again.";
		}
		launcher_start = false;
	}
	if (mode != Mode::Walking)
		input->clear();
}

// Read exactly one message at a time. Limit work per game tick even if the
// compositor is continuously writable. Never read past the validated prefix.
bool Workstation::receive()
{
	if (reader) {
		const auto end = Clock::now() + std::chrono::milliseconds(8);
		while (Clock::now() < end) {
			auto message = reader->next();
			if (!message)
				return reader->open();
			if (!receive(message->header.data(), message->header.size(),
					message->payload.get(), message->size))
				return false;
			if (!reader)
				return true;
			reader->recycle(std::move(*message));
		}
		return true;
	}
	for (int i = 0; i < 32; ++i) {
		if (!received)
			buffer.resize(8);
		const ssize_t count = recv(fd, buffer.data() + received, buffer.size() - received, 0);
		if (count < 0)
			return errno == EAGAIN || errno == EINTR;
		if (!count)
			return false;
		received += count;
		if (received != buffer.size())
			continue;
		const u32 header = readLE(buffer.data()), size = readLE(buffer.data() + 4);
		if (!header || header > 65536 || size > 64 * 1024 * 1024)
			return false;
		if (received == 8) {
			buffer.resize(8 + header + size);
			continue;
		}
		const char *start = buffer.data() + 8;
		received = 0;
		if (!receive(start, header, start + header, size))
			return false;
	}
	return true;
}

bool Workstation::receive(const char *header, size_t length, const char *payload, u32 size)
{
	Json::Value msg;
	Json::CharReaderBuilder builder;
	builder["failIfExtra"] = true;
	builder["rejectDupKeys"] = true;
	builder["stackLimit"] = 64;
	std::unique_ptr<Json::CharReader> parser(builder.newCharReader());
	try {
		if (!parser->parse(header, header + length, &msg, nullptr))
			return false;
	} catch (const Json::Exception &) {
		return false; // nested too deeply
	}
	return msg.isObject() && handle(msg, payload, size);
}

bool Workstation::handle(const Json::Value &msg, const char *pixels, u32 size)
{
	if (bots) {
		if (bots->handle(msg, pixels, size))
			return true;
		errorstream << "BlockyOS bridge message refused: " << compact(msg["type"]) << std::endl;
		return false;
	}
	const auto &type = msg["type"];
	if (!ready) {
		if (size || type != "hello" || msg["version"] != 0)
			return false;
		ready = true;
		actionstream << "BlockyOS bridge ready" << std::endl;
		return true;
	}
	if (size && type != "frame")
		return false;
	const auto &id = msg["surface"];
	if (type == "hello") {
		agents = msg["version"] == 2;
#ifdef BLOCKYOS_AGENT_APPS
		app_access = msg["version"] == 3;
		agents |= app_access;
#endif
		if (agents)
			for (const auto &s : stations)
				character(s, true);
		return agents || msg["version"] == 1;
	}
#ifdef BLOCKYOS_AGENT_APPS
	if (type == "app_waiting" || type == "app_place" || type == "app_check" || type == "app_prompt" ||
			 type == "app_started" || type == "app_ended")
		return app_access && appMessage(msg);
#endif
	if (type == "catalog_sync" || type == "catalog_upsert") {
		auto store = [this](const Json::Value &entry) {
			if (entry["app_key"].isString() && entry["name"].isString())
				catalog[entry["app_key"].asString()] = entry["name"].asString();
		};
		if (type == "catalog_sync") {
			synced = true;
			catalog.clear();
			for (const auto &entry : msg["entries"])
				store(entry);
		} else {
			store(msg["entry"]);
		}
		return true;
	}
	if (type == "catalog_remove" && msg["app_key"].isString()) {
		catalog.erase(msg["app_key"].asString());
		return true;
	}
	if (type == "focus_changed" && id.isNull()) {
		// Escape may have been followed by another click before the
		// release arrived. A release ends typing, never grants focus,
		// and cannot answer the newer request. Pending still times out.
		if (mode == Mode::Typing) {
			selected->save_requested = false;
			mode = Mode::Walking;
			selected = nullptr;
		}
		return true;
	}
	if (!id.isUInt() || !id.asUInt())
		return false;
	Station *station = nullptr;
	for (auto &candidate : stations) {
		if (candidate.surface == id.asUInt())
			station = &candidate;
	}
	const u32 surface = id.asUInt();
	auto overflow = unplaced.find(surface);
	if (type == "surface_created") {
		if (station || overflow != unplaced.end() ||
				(msg.isMember("agent_secondary") && !msg["agent_secondary"].isBool()))
			return false;
		v3s16 pos;
		std::string role;
		Station *display = nullptr;
		// Rebuild the local anchor from a compositor-held token on reconnect.
		if (msg.isMember("instance_token")) {
			if (!msg["instance_token"].isString() || !msg["app_key"].isString())
				return false;
			std::istringstream in(msg["instance_token"].asString());
			char a, b, c;
			if (!(in >> a >> pos.X >> b >> pos.Y >> c >> pos.Z) ||
					a != 'p' || b != ':' || c != ':' || !in.eof())
				return false;
			role = msg["app_key"].asString();
#ifdef BLOCKYOS_AGENT_APPS
			if (msg["private_browser"].isString())
				role = msg["private_browser"].asString();
#endif
		} else {
			for (auto &candidate : stations) {
				if (candidate.socket && msg["role"] == candidate.role) {
					display = &candidate;
					break;
				}
			}
			if (!display)
				return false;
			pos = display->anchor;
			role = display->role;
		}
		station = display && !display->surface ? display : addStation(pos, "", role);
		const bool primary = (role == "agent" || role.rfind("agent:", 0) == 0) &&
				msg["agent_secondary"] != true;
		if (!station) {
			unplaced.emplace(surface, primary);
			return true;
		}
		if (display) {
			station->socket = display->socket;
			station->node = display->node;
		}
		station->surface = surface;
		station->agent_primary = primary;
#ifdef BLOCKYOS_AGENT_APPS
		station->private_browser = msg["private_browser"].isString();
#endif
		character(*station, true);
		if (mode == Mode::Starting && selected == station)
			deadline = Clock::now() + std::chrono::seconds(8);
		return true;
	}
	if (!station && overflow == unplaced.end())
		return false;
	if (type == "frame") {
		const bool first = station && !station->texture;
		if (!msg["serial"].isUInt64() || !upload(station ? &station->texture : nullptr,
				surface, msg, pixels, size))
			return false;
		if (!sendMessage(R"({"type":"frame_ack","surface":)" + std::to_string(surface) +
				R"(,"serial":)" + std::to_string(msg["serial"].asUInt64()) + "}"))
			return false;
		if (station && mode == Mode::Starting && station == selected)
			focus();
		// A dialog can map before the first focus reply. The newer request
		// supersedes it, but a background block must never take focus.
		else if (first && selected && mode != Mode::Walking && active &&
				selected->anchor == station->anchor && selected->role == station->role &&
				selected->socket == station->socket && surface > selected->surface &&
				occupant(station->anchor) == station)
			openStation(*station);
		return true;
	}
	if (type == "agent_request" || type == "agent_cancel")
		return agents && (station ? station->agent_primary : overflow->second) &&
				agentRequest(surface, msg);
	if (!station) {
		if (type == "surface_destroyed") {
			unplaced.erase(overflow);
			return true;
		}
		return type == "surface_size";
	}
	if (type == "pointer_position") {
		if (station == selected && msg["x"].isInt() && msg["y"].isInt()) {
			cursor_x = msg["x"].asInt();
			cursor_y = msg["y"].asInt();
		}
	} else if (type == "focus_changed") {
		// A cancelled click on the same surface may still be in flight.
		// Older v0 seats don't echo a request number.
		const auto &request = msg["request"];
		if (!request.isNull() && (!request.isUInt64() || request.asUInt64() != focus_request))
			return true;
		if (mode == Mode::Pending && active && station == selected && station->texture) {
			mode = Mode::Typing;
			launcher_start = false;
			block_app.clear();
			actionstream << "BlockyOS typing on surface " << surface << std::endl;
		}
	} else if (type == "surface_destroyed") {
		actionstream << "BlockyOS detached surface " << surface << std::endl;
		if (launcher_start && selected == station) {
			launcher_start = false;
			palette = true;
			message = "The app closed before it opened.";
		}
		resetSurface(*station);
		for (auto &block : blocks) {
			if (block.surface == surface) {
				auto *other = occupant(block.pos);
				block.surface = other ? other->surface : 0;
				if (!block.surface)
					block.status = "Free";
				message.clear();
			}
		}
	} else if (type != "surface_size") {
		return false;
	}
	return true;
}

static bool replace(video::ITexture *texture, const core::rect<s32> &area, const char *pixels, u32 pitch)
{
	if (texture->updateArea(area, pixels, pitch))
		return true;
	auto *dest = static_cast<char *>(texture->lock(video::ETLM_READ_WRITE));
	if (!dest)
		return false;
	for (s32 y = 0; y < area.getHeight(); ++y)
		memcpy(dest + (area.UpperLeftCorner.Y + y) * texture->getPitch() + area.UpperLeftCorner.X * 4,
				pixels + size_t(y) * pitch, area.getWidth() * 4);
	texture->unlock();
	return true;
}

bool Workstation::upload(video::ITexture **target, u32 surface, const Json::Value &msg,
		const char *pixels, u32 size)
{
	if (!msg["width"].isUInt() || !msg["height"].isUInt() || !msg["stride"].isUInt() ||
			(msg["format"] != "argb8888" && msg["format"] != "xrgb8888"))
		return false;
	const u32 w = msg["width"].asUInt(), h = msg["height"].asUInt();
	const u32 stride = msg["stride"].asUInt();
	if (!w || !h || w > 8192 || h > 8192 || stride < w * 4)
		return false;
	core::rect<s32> area(0, 0, w, h);
	if (const auto &damage = msg["damage"]; bots && damage.isObject() && damage["x"].isUInt() &&
			damage["y"].isUInt() && damage["width"].isUInt() && damage["height"].isUInt()) {
		const u64 x = damage["x"].asUInt(), y = damage["y"].asUInt();
		const u64 right = x + damage["width"].asUInt(), bottom = y + damage["height"].asUInt();
		if (right <= w && bottom <= h)
			area = core::rect<s32>(x, y, right, bottom);
	}
	const core::dimension2du dimensions(w, h);
	const bool whole = static_cast<u64>(stride) * h == size;
	if (!whole) {
		// Only the damaged pixels, for a panel that is already here.
		return bots && target && *target && (*target)->getSize() == dimensions && area.getArea() > 0 &&
				size == static_cast<u64>(area.getArea()) * 4 && replace(*target, area, pixels, area.getWidth() * 4);
	}
	if (!target)
		return true;
	auto &texture = *target;
	if (!texture || texture->getSize() != dimensions) {
		area = core::rect<s32>(0, 0, w, h);
		if (texture)
			driver->removeTexture(texture);
		const bool mipmaps = driver->getTextureCreationFlag(video::ETCF_CREATE_MIP_MAPS);
		driver->setTextureCreationFlag(video::ETCF_CREATE_MIP_MAPS, false);
		const std::string name = std::string("#blockyos/") + std::to_string(surface);
		texture = driver->addTexture(dimensions, name.c_str(), video::ECF_A8R8G8B8);
		driver->setTextureCreationFlag(video::ETCF_CREATE_MIP_MAPS, mipmaps);
		if (!texture || texture->getSize() != dimensions ||
				texture->getColorFormat() != video::ECF_A8R8G8B8 || texture->getPitch() < w * 4)
			return false;
		actionstream << "BlockyOS texture " << w << "x" << h << std::endl;
	}
	if (bots)
		return !area.getArea() || replace(texture, area, pixels +
				size_t(area.UpperLeftCorner.Y) * stride + area.UpperLeftCorner.X * 4, stride);
	auto *dest = static_cast<char *>(texture->lock(video::ETLM_WRITE_ONLY));
	if (!dest)
		return false;
	// On little-endian Linux both shm formats store B,G,R in memory order.
	// Both draws are opaque, ignoring X and compositing premultiplied A on black.
	for (u32 y = 0; y < h; ++y)
		memcpy(dest + y * texture->getPitch(), pixels + y * stride, w * 4);
	texture->unlock();
	return true;
}

bool Workstation::isScreen(const std::string &name)
{
	return name == "blockyos:app_block" || name == "blockyos:app_store" ||
			name == "blockyos:terminal" || name == "blockyos:browser" ||
			name == "blockyos:agent" || name == "blockyos:claude" ||
			name == "blockyos:codex" || name == "blockyos:editor" ||
			name == "blockyos:monitor";
}

bool Workstation::isCharacter(const GenericCAO *object)
{
	return object && !object->isPlayer() && object->getProperties().is_visible &&
			object->getProperties().visual == OBJECTVISUAL_MESH &&
			object->getProperties().mesh == "blockyos_character.glb";
}

void Workstation::usedObject(const GenericCAO *object)
{
	// Only using a character may open a conversation.
	right_click = isCharacter(object) ? Clock::now() : Clock::time_point{};
}

void Workstation::updateTarget(Client *client, const PointedThing &pointed)
{
	auto &map = client->getEnv().getClientMap();
	targeted = nullptr;
	const auto object_at = [&] (const PointedThing &p) {
		return p.type == POINTEDTHING_OBJECT ? dynamic_cast<GenericCAO *>(
				client->getEnv().getActiveObject(p.object_id)) : nullptr;
	};
	// Talk to the character that was aimed at, even if the view has moved since.
	if (use_character && talk_target && ready && active && !isMenuActive()) {
		if (auto *object = object_at(*talk_target); isCharacter(object)) {
			usedObject(object);
			client->interact(INTERACT_PLACE, *talk_target);
		}
	}
	use_character = false;
	talk_target = isCharacter(object_at(pointed)) ?
			std::optional<PointedThing>(pointed) : std::nullopt;
	const auto pos = pointed.node_undersurface;
	const auto *def = map.getNodeDefManager();
	const auto name_at = [&] (v3s16 p) -> const std::string & {
		return def->get(map.getNode(p)).name;
	};
	const bool on_node = pointed.type == POINTEDTHING_NODE;
	const bool menus = ready && active && !isMenuActive();
	// A press opens the block it was made on, even if the view has moved since.
	// A node can supply the inventory location only. Files require a second,
	// local action inside the client-created menu.
	if (open_chest && chest && name_at(*chest) == "blockyos:chest" && menus)
		showChest(client, *chest);
	open_chest = false;
	chest = on_node && name_at(pos) == "blockyos:chest" ?
			std::optional<v3s16>(pos) : std::nullopt;
	if (bots)
		return;
	if (pick_app && screen && isScreen(name_at(*screen)) && menus)
		showApps(client, *screen, name_at(*screen));
	pick_app = false;
	screen = on_node && isScreen(name_at(pos)) ? std::optional<v3s16>(pos) : std::nullopt;
	if (choice && !choice->app.empty() && isMenuActive()) {
		// Picked from the list. Close the form, then launch on the next frame.
		if (auto *menu = dynamic_cast<GUIFormSpecMenu *>(g_menumgr.tryGetTopMenu()))
			menu->quitMenu();
	} else if (choice && !choice->app.empty()) {
		if (menus && name_at(choice->pos) == choice->node)
			activate(*choice);
		choice.reset();
	}
	if (!pending_app.empty()) {
		if (ready && active && mode == Mode::Walking && !isMenuActive())
			launchShortcut(client, pending_app);
		pending_app.clear();
	}
	for (auto &station : stations) {
		if (!station.socket && !station.surface && selected != &station)
			continue;
		const auto block = map.getNode(station.anchor);
		const auto &name = def->get(block).name;
		if (station.node.empty() && isScreen(name))
			station.node = name;
		// Any app block placed back at an app's position shows it again.
		station.visible = station.socket ? name == station.node : isScreen(name);
		station.lost = station.surface && !station.socket && !station.visible &&
				name != "ignore"; // not loaded yet
#ifdef BLOCKYOS_AGENT_APPS
		if (station.lost && station.private_browser) {
			sendMessage(R"({"type":"private_removed","surface":)" + std::to_string(station.surface) + "}");
			station.private_browser = false;
		}
#endif
		station.dir = block.getFaceDir(def) % 4;
		if (station.visible && pointed.type == POINTEDTHING_NODE &&
				pos == station.anchor && occupant(pos) == &station)
			targeted = &station;
	}
#ifdef BLOCKYOS_AGENT_APPS
	for (const auto &station : stations) {
		if (station.visible)
			continue;
		if (station.surface) {
			for (const auto &[request, p] : waiting) {
				if (p.agent == station.surface || p.surface == station.surface) {
					sendMessage(R"({"type":"app_stop","agent":)" + std::to_string(p.agent) + "}");
					break;
				}
			}
		}
		if (permission && station.surface && permission->surface == station.surface)
			answerPermission(false);
		const auto grant = grants.find(station.surface);
		if (grant != grants.end()) {
			sendMessage(R"({"type":"app_stop","agent":)" + std::to_string(grant->second.agent) + "}");
			break;
		}
	}
#endif
	if (closing && !closing->visible)
		closing = nullptr;
	if (selected && !selected->visible)
		leave();
#ifdef BLOCKYOS_RIG_STATE
	// Observations only. Never read commands, paths or arguments from the game.
	static Clock::time_point next{};
	if (ready && Clock::now() >= next && getenv("BLOCKYOS_RIG_STATE") &&
			!strcmp(getenv("BLOCKYOS_RIG_STATE"), "1")) {
		next = Clock::now() + std::chrono::milliseconds(100);
		const LocalPlayer *player = client->getEnv().getLocalPlayer();
		const auto pos = player->getPosition() / BS;
		Json::Value state;
		state["pid"] = getpid();
		state["pos"].append(pos.X);
		state["pos"].append(pos.Y);
		state["pos"].append(pos.Z);
		state["yaw"] = player->getYaw();
		state["pitch"] = player->getPitch();
		state["targeted"] = targeted == &stations[0];
		auto *texture = stations[0].texture;
		state["typing"] = mode == Mode::Typing;
		if (texture) {
			state["texture"].append(texture->getSize().Width);
			state["texture"].append(texture->getSize().Height);
		}
		if (!fs::safeWriteToFile("/run/blockyos-rig/player.json", state.toStyledString()))
			errorstream << "BLOCKYOS-RIG-HOOK: player state write failed" << std::endl;
	}
#endif
}

void Workstation::drawBlock(v3s16 offset)
{
	for (const auto &station : stations)
		if (station.texture && occupant(station.anchor) == &station)
			drawStation(station, offset);
}

void Workstation::drawStation(const Station &station, v3s16 offset)
{
	auto *texture = station.texture;
	if (!texture || !station.visible)
		return;
	const auto center = intToFloat(station.anchor - offset, BS);
	const float x = center.X, y = center.Y + BS / 32, z = center.Z - 0.502f * BS;
	const float r = 0.375f * BS, h = 0.344f * BS;
	const video::SColor white(255, 255, 255, 255);
	video::S3DVertex quad[] = {
		{x-r, y+h, z, 0, 0, -1, white, 0, 0},
		{x+r, y+h, z, 0, 0, -1, white, 1, 0},
		{x+r, y-h, z, 0, 0, -1, white, 1, 1},
		{x-r, y-h, z, 0, 0, -1, white, 0, 1},
	};
	for (auto &v : quad)
		v.Pos.rotateXZBy(-90 * station.dir, center);
	const u16 indices[] = {0, 1, 2, 0, 2, 3};
	video::SMaterial material;
	material.UseMipMaps = false;
	material.setTexture(0, texture);
#ifdef BLOCKYOS_AGENT_APPS
	if (grants.count(station.surface) || (permission && permission->surface == station.surface)) {
		// Lay a larger, opaque gold quad just behind the window.
		video::S3DVertex border[4];
		for (int i = 0; i < 4; ++i) {
			border[i] = quad[i];
			auto &v = border[i];
			v.Pos.rotateXZBy(90 * station.dir, center);
			v.Pos.X = x + (v.Pos.X - x) * 1.09f;
			v.Pos.Y = y + (v.Pos.Y - y) * 1.09f;
			v.Pos.Z += BS * 0.001f;
			v.Pos.rotateXZBy(-90 * station.dir, center);
			v.Color = {255, 255, 194, 56};
		}
		driver->setMaterial(video::SMaterial());
		driver->drawVertexPrimitiveList(border, 4, indices, 2);
	}
#endif
	driver->setMaterial(material);
	driver->drawVertexPrimitiveList(quad, 4, indices, 2);
}

std::string Workstation::binding(const std::string &setting, bool keyboard_only)
{
	for (const auto &key : getKeySetting(setting)) {
		if (key.getSourceType() == KeyPress::InputSourceType::KEYBOARD ||
				(!keyboard_only && key.getSourceType() == KeyPress::InputSourceType::MOUSE))
			return key.name();
	}
	return "Unbound";
}

std::string Workstation::pauseForm() const
{
	auto key = [](const char *setting) {
		auto label = binding(setting);
		str_formspec_escape(label);
		return label;
	};
	// The Arch package supplies the login mark. A standalone checkout
	// should not request a missing image from the texture source.
	const std::string title = fs::PathExists(porting::path_share +
			"/textures/base/pack/blockyos_wordmark.png") ?
			"image[0.68,0.78;4.9,1;blockyos_wordmark.png]" :
			"label[2.4,1.28;BlockyOS]";
	return "formspec_version[6]size[14,8.3]bgcolor[#12251ECD;both;#10251C88]"
		"box[0,0;14,8.3;#39291EFF]box[0.08,0.08;13.84,8.14;#B17A47FF]"
		"box[0.16,0.16;13.68,7.98;#71482FFF]box[0.24,0.24;13.52,7.82;#193229FF]" + title +
		"style_type[label;textcolor=#FFF8E4]"
		"style_type[button;bgcolor=#85603F;textcolor=#FFF8E4]"
		"style_type[button:focused;bgcolor=#557F38]"
		"style_type[button:hovered;bgcolor=#78A64E]"
		"style_type[button:pressed;bgcolor=#345027]"
		"set_focus[btn_continue;true]"
		"button_exit[0.72,2.5;4.8,1;btn_continue;Resume]"
		"button_exit[0.72,3.8;4.8,1;btn_inventory;Inventory    (" + key("keymap_inventory") + ")]"
		"button[0.72,5.1;4.8,1;btn_settings;Settings]"
		"box[6,0.72;0.04,6.86;#46604BFF]"
		"style_type[label;textcolor=#BDE288;font=bold]"
		"label[6.55,1;World]label[6.55,4.97;" + (bots ? "Bots" : "Apps") + "]"
		"style_type[label;textcolor=#FFF8E4;font=normal]"
		"label[6.55,1.72;Move / look]label[9.7,1.72;" + key("keymap_forward") + " " +
			key("keymap_left") + " " + key("keymap_backward") + " " + key("keymap_right") + "  /  Mouse]"
		"label[6.55,2.32;Jump / sneak]label[9.7,2.32;" + key("keymap_jump") + "  /  " + key("keymap_sneak") + "]"
		"label[6.55,2.92;Sprint / view]label[9.7,2.92;" + key("keymap_aux1") + "  /  " + key("keymap_camera_mode") + "]"
		"label[6.55,3.52;Select / drop]label[9.7,3.52;1-9 or scroll  /  " + key("keymap_drop") + "]"
		"label[6.55,4.12;Dig / place]label[9.7,4.12;" + key("keymap_dig") + "  /  " + key("keymap_place") + "]" + (bots ?
		"label[6.55,5.67;Talk]label[9.7,5.67;Right click / Enter]"
		"label[6.55,6.27;Dictate]label[9.7,6.27;Hold " + key("keymap_blockyos_talk") + "]"
		"label[6.55,6.87;Go to who needs you]label[9.7,6.87;" + key("keymap_blockyos_next") + "]"
		"label[6.55,7.47;Close a conversation]label[9.7,7.47;Esc]" :
		"label[6.55,5.67;Open / type]label[9.7,5.67;Enter / Right click]"
		"label[6.55,6.27;Stop typing / resize]label[9.7,6.27;Esc  /  F9]"
		"label[6.55,6.87;Close app]label[9.7,6.87;Super+W / F10]"
		"label[6.55,7.47;F6  Swap     F7  Next app     F8  Tile]");
}

bool Workstation::wantsCursor() const
{
#ifdef BLOCKYOS_AGENT_APPS
	if (permission)
		return true;
#endif
	return bots && bots->isOpen();
}

void Workstation::drawFocused()
{
	if (bots) {
		bots->draw();
		return;
	}
#ifdef BLOCKYOS_AGENT_APPS
	if (permission) {
		drawPermission();
		return;
	}
	drawNormal();
	drawAccess();
}

void Workstation::drawNormal()
{
#endif
	if (closing) {
		drawClose();
		return;
	}
	if (isMenuActive())
		return;
	if (palette) {
		drawPalette();
		return;
	}
	if (mode == Mode::Walking || launcher_start) {
		auto *font = g_fontengine->getFont();
		const auto hint = utf8_to_wide(launcher_start ? "Opening app...     Esc  Keep walking" :
				binding("keymap_inventory") + "  Inventory     Tab  Apps     Super+K  Keys     Esc  Pause");
		const auto size = font->getDimension(hint.c_str());
		const int right = driver->getScreenSize().Width - 14;
		if (right > (int)size.Width + 40) {
			const core::rect<s32> box(right - size.Width - 24, 14, right, size.Height + 30);
			driver->draw2DRectangle(video::SColor(224, 25, 44, 36), box);
			font->draw(hint.c_str(), box, video::SColor(255, 255, 248, 228), true, true);
		}
		return;
	}
	if (mode != Mode::Typing || !selected || !selected->texture)
		return;
	drawWindows();
}

namespace {
bool coordinate(const Json::Value &v)
{
	return v.isInt() && v.type() != Json::realValue && v.asInt() >= -31000 && v.asInt() <= 31000;
}

bool position(const Json::Value &v)
{
	return v.isArray() && v.size() == 3 && coordinate(v[0]) && coordinate(v[1]) &&
			coordinate(v[2]);
}

bool nodeName(const Json::Value &v)
{
	if (!v.isString())
		return false;
	const auto name = v.asString();
	return name.size() > 9 && name.size() <= 105 && name.rfind("blockyos:", 0) == 0 &&
			name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_", 9) == std::string::npos;
}

bool validArgs(const std::string &action, const Json::Value &args)
{
	if (!args.isObject())
		return false;
	if (action == "come_here")
		return args.empty();
	if (action == "look")
		return args.size() == 1 && coordinate(args["radius"]) &&
				args["radius"].asInt() >= 1 && args["radius"].asInt() <= 12;
	if (action == "say")
		return args.size() == 1 && args["text"].isString() &&
				utf8_to_wide(args["text"].asString()).size() <= 120;
	if (action == "status")
		return args.size() == 1 && (args["state"] == "working" ||
				args["state"] == "waiting" || args["state"] == "done");
	if (!coordinate(args["x"]) || !coordinate(args["y"]) || !coordinate(args["z"]))
		return false;
	if (action == "place")
		return args.size() == 4 && nodeName(args["node"]);
	return args.size() == 3 && (action == "walk_to" || action == "face" || action == "dig");
}

bool validData(const std::string &action, const Json::Value &status,
		const Json::Value &data, const NodeDefManager *def)
{
	if (!data.isObject())
		return false;
	if (status != "ok")
		return data.empty() && (status == "blocked" || status == "too_far" ||
				status == "protected" || status == "no_item" || status == "limit" ||
				status == "cancelled" || status == "timeout" ||
				status == "unavailable" || status == "invalid");
	auto registered = [def](const Json::Value &v) {
		return v == "blockyos:unknown" ||
				(nodeName(v) && def->get(v.asString()).name == v.asString());
	};
	if (action == "dig")
		return data.size() == 1 && registered(data["node"]);
	if (action == "walk_to" || action == "come_here")
		return data.size() == 1 && position(data["position"]);
	if (action != "look")
		return data.empty();
	const auto &blocks = data["blocks"];
	if (data.size() != 5 || !position(data["position"]) || !position(data["person"]) ||
			!coordinate(data["facing"]) || data["facing"].asInt() < 0 ||
			data["facing"].asInt() >= 360 || !data["truncated"].isBool() ||
			!blocks.isArray() || blocks.size() > 400)
		return false;
	for (const auto &b : blocks)
		if (!b.isArray() || b.size() != 4 || !coordinate(b[0]) || !coordinate(b[1]) ||
				!coordinate(b[2]) || !registered(b[3]))
			return false;
	return true;
}
} // namespace

void Workstation::character(const Station &station, bool spawn)
{
	if (!agents || !station.surface || !station.agent_primary)
		return;
	Json::Value msg;
	msg["type"] = spawn ? "spawn" : "despawn";
	msg["surface"] = station.surface;
	msg["pos"].append(station.anchor.X);
	msg["pos"].append(station.anchor.Y);
	msg["pos"].append(station.anchor.Z);
	game->sendInventoryFields("blockyos:agent", {{"json", compact(msg)}});
}

bool Workstation::agentRequest(u32 surface, const Json::Value &msg)
{
	if (!msg["request"].isUInt64() ||
			msg["request"].type() == Json::realValue || !msg["request"].asUInt64())
		return false;
	const u64 request = msg["request"].asUInt64();
	if (msg["type"] == "agent_cancel") {
		if (msg.size() != 3)
			return false;
		auto it = actions.find(surface);
		if (it == actions.end() || it->second.request != request)
			return true;
		actions.erase(it);
	} else {
		if (msg.size() != 5 || !msg["action"].isString() ||
				!validArgs(msg["action"].asString(), msg["args"]) ||
				actions.count(surface))
			return false;
		if (unplaced.count(surface)) {
			Json::Value reply;
			reply["type"] = "agent_result";
			reply["surface"] = surface;
			reply["request"] = request;
			reply["status"] = "unavailable";
			reply["data"] = Json::objectValue;
			return sendMessage(compact(reply));
		}
		actions[surface] = {request, msg["action"].asString()};
	}
	game->sendInventoryFields("blockyos:agent", {{"json", compact(msg)}});
	return true;
}

void Workstation::agentResult(const std::string &body)
{
	if (!agents || body.size() > 65536)
		return;
	Json::CharReaderBuilder builder;
	builder["failIfExtra"] = true;
	builder["rejectDupKeys"] = true;
	builder["stackLimit"] = 32;
	Json::Value parsed;
	try {
		std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
		if (!reader->parse(body.data(), body.data() + body.size(), &parsed, nullptr))
			return;
	} catch (const Json::Exception &) {
		return;
	}
	const auto &msg = parsed;
	if (!msg.isObject() || (bots && bots->fromGame(msg)))
		return;
	if (msg["type"] == "ready" && msg.size() == 1) {
		for (const auto &s : stations)
			character(s, true);
		return;
	}
	if (!msg["surface"].isUInt() || msg["surface"].type() == Json::realValue)
		return;
	const auto surface = msg["surface"].asUInt();
	if (msg["type"] == "stop" && msg.size() == 2) {
		for (const auto &s : stations)
			if (s.surface == surface && s.agent_primary)
				sendMessage(R"({"type":"agent_stop","surface":)" + std::to_string(surface) + "}");
		return;
	}
	if (msg["type"] == "talk" && msg.size() == 2) {
		if (!active || capturesInput() || isMenuActive() || !device->isWindowFocused() ||
				right_click == Clock::time_point{} ||
				Clock::now() - right_click > std::chrono::milliseconds(500))
			return;
		right_click = {};
		for (auto &s : stations) {
			if (s.surface == surface && s.texture && s.agent_primary) {
				openStation(s);
				break;
			}
		}
		return;
	}
	auto it = actions.find(surface);
	if (it == actions.end() || msg["type"] != "agent_result" ||
			!msg["request"].isUInt64() || msg["request"].type() == Json::realValue ||
			msg["request"].asUInt64() != it->second.request)
		return;
	auto reply = msg;
	if (msg.size() != 5 || !msg["status"].isString() || !msg.isMember("data") ||
			!validData(it->second.action, msg["status"], msg["data"],
			game->getNodeDefManager())) {
		reply = Json::objectValue;
		reply["type"] = "agent_result";
		reply["surface"] = surface;
		reply["request"] = msg["request"];
		reply["status"] = "invalid";
		reply["data"] = Json::objectValue;
	}
	actions.erase(it);
	sendMessage(compact(reply));
}

#ifdef BLOCKYOS_AGENT_APPS
void Workstation::answerPermission(bool allow)
{
	Json::Value msg;
	msg["type"] = "app_answer";
	msg["request"] = Json::UInt64(permission->request);
	msg["allow"] = allow;
	msg["always"] = allow && permission->allow == 2;
	if (allow && !permission->surface) {
		if (auto pos = browserBlock(permission->agent)) {
			msg["block"].append(pos->X);
			msg["block"].append(pos->Y);
			msg["block"].append(pos->Z);
		}
	}
	msg["mouse"] = permission->mouse;
	if (permission->visible != Clock::time_point{})
		input->clear();
	permission.reset();
	sendMessage(compact(msg));
}

bool Workstation::busyForPermission() const
{
	return mode != Mode::Walking || closing || palette || (choice && !choice->app.empty()) ||
			pick_app || open_chest || !pending_app.empty() || isMenuActive();
}

bool Workstation::appMessage(const Json::Value &msg)
{
	if (!msg["request"].isUInt64() || !msg["surface"].isUInt() || !msg["agent"].isUInt())
		return false;
	const auto request = msg["request"].asUInt64();
	const auto surface = msg["surface"].asUInt(), agent = msg["agent"].asUInt();
	if (msg["type"] == "app_ended") {
		waiting.erase(request);
		if (permission && permission->request == request)
			permission.reset();
		if (grants.count(surface) && grants.at(surface).request == request)
			grants.erase(surface);
		return true;
	}
	if (!msg["who"].isString() || !msg["app"].isString())
		return false;
	Permission p{request, agent, surface, msg["who"].asString(), msg["app"].asString()};
	p.own = msg["own"].asBool();
	if (msg["type"] == "app_waiting") {
		waiting.emplace(request, p);
		actionstream << "BlockyOS app request waiting" << std::endl;
		return true;
	}
	Station *target = nullptr;
	bool character = false;
	for (auto &s : stations) {
		if (s.surface == agent && s.agent_primary && s.texture && s.visible)
			character = true;
		if (s.surface == surface && s.texture && s.visible)
			target = &s;
	}
	if (msg["type"] == "app_prompt" || msg["type"] == "app_place" || msg["type"] == "app_check") {
		if (permission)
			return false;
		permission = p;
		if (!character || (!target && (surface || !p.own)) || !active || busyForPermission()) {
			answerPermission(false);
			return true;
		}
		if (!surface && p.own && !browserBlock(agent)) {
			permission.reset();
			sendMessage(R"({"type":"app_no_block","request":)" + std::to_string(request) + "}");
			return true;
		}
		if (msg["type"] != "app_prompt") {
			answerPermission(true);
			return true;
		}
		menu_keys = held_keys;
		super = false;
		input->clear();
		return true;
	}
	if (!character || !target || !active) {
		sendMessage(R"({"type":"app_stop","agent":)" + std::to_string(agent) + "}");
		return true;
	}
	grants.emplace(surface, p);
	Json::Value walk;
	walk["type"] = "stand_by";
	walk["surface"] = agent;
	walk["pos"].append(target->anchor.X);
	walk["pos"].append(target->anchor.Y);
	walk["pos"].append(target->anchor.Z);
	game->sendInventoryFields("blockyos:agent", {{"json", compact(walk)}});
	return true;
}
#endif
