// SPDX-License-Identifier: MIT
// Copyright (c) 2026 BlockyOS contributors

#include "bots.h"
#include "workstation.h"
#include "client.h"
#include "clientmap.h"
#include "client/camera.h"
#include "client/content_cao.h"
#include "client/localplayer.h"
#include "client/renderingengine.h"
#include "gui/mainmenumanager.h"
#include "inputhandler.h"
#include "log.h"
#include "nodedef.h"
#include "raycast.h"
#include "util/string.h"
#include <IVideoDriver.h>
#include <json/json.h>
#include <cmath>
#include "evdev_codes.h"

using std::to_string;

namespace {
constexpr float TALK_RANGE = 10 * BS;
constexpr u32 LEFT_SUPER = 227, RIGHT_SUPER = 231, LEFT_CTRL = 224, RIGHT_CTRL = 228;

bool isWhole(const Json::Value &v)
{
	return v.isUInt() && v.type() != Json::realValue;
}

bool isList(const Json::Value &v, u32 most)
{
	if (!v.isNull() && (!v.isArray() || v.size() > most))
		return false;
	for (const auto &item : v)
		if (!item.isObject())
			return false;
	return true;
}

// Can a person at `eye` see `target`? Plants and glass do not hide anyone.
bool canSee(ClientMap &map, v3f eye, v3f target)
{
	const auto *def = map.getNodeDefManager();
	voxalgo::VoxelLineIterator line(eye / BS, (target - eye) / BS);
	for (; line.m_current_index <= line.m_last_index; line.next())
		if (def->get(map.getNode(line.m_current_node_pos)).drawtype == NDT_NORMAL)
			return false;
	return true;
}
}

void Bots::reset()
{
	close(false);
	for (auto &[surface, panel] : panels)
		if (panel.texture)
			session.driver->removeTexture(panel.texture);
	panels.clear();
	characters.clear();
	talking.reset();
	needs.clear();
	notes.clear();
	note_shown.clear();
	voice = {};
	world.clear();
	names.clear();
	connected = false;
}

bool Bots::handle(const Json::Value &msg, const char *pixels, u32 size)
{
	const auto &type = msg["type"];
	if (size && type != "frame")
		return false;
	if (type == "hello") {
		// A host may greet with version 0 first, as the compositor does.
		if (connected || (msg["version"] != 0 && msg["version"] != 4))
			return false;
		if (msg["version"] == 4) {
			connected = session.ready = session.agents = true;
			actionstream << "BlockyOS bots ready" << std::endl;
		}
		return true;
	}
	if (!connected)
		return false;
	if (type == "world_state")
		return setWorld(msg);
	if (type == "hud")
		return setHud(msg);

	const auto &id = msg["surface"];
	if (type == "focus_changed" && id.isNull()) {
		// Also how the host closes a panel. An older release must not cancel
		// a newer request.
		if (confirmed)
			close(false);
		return true;
	}
	if (!isWhole(id) || !id.asUInt())
		return false;
	const u32 surface = id.asUInt();
	const auto found = panels.find(surface);
	if (type == "surface_created") {
		if (found != panels.end() || (msg["role"] != "bot" && msg["role"] != "app"))
			return false;
		panels[surface].bot = msg["role"] == "bot";
		if (panels.size() == 1)
			asked = layout().getSize();
		return askSize(surface);
	}
	if (found == panels.end())
		return type == "open"; // Harmless, and the host may be a step behind.
	auto &panel = found->second;
	if (type == "open") {
		if (!shown && no_menu)
			open(surface);
		return true;
	}
	if (type == "frame")
		return msg["serial"].isUInt64() &&
				session.upload(&panel.texture, surface, msg, pixels, size) &&
				session.sendMessage(R"({"type":"frame_ack","surface":)" + to_string(surface) +
						R"(,"serial":)" + to_string(msg["serial"].asUInt64()) + "}");
	if (type == "focus_changed") {
		const auto &request = msg["request"];
		if (surface == shown && !confirmed && (request.isNull() ||
				(request.isUInt64() && request.asUInt64() == session.focus_request)))
			confirm();
		return true;
	}
	if (type == "agent_request" || type == "agent_cancel")
		return panel.bot && session.agentRequest(surface, msg);
	if (type == "surface_destroyed") {
		if (shown == surface)
			close(false);
		if (panel.texture)
			session.driver->removeTexture(panel.texture);
		session.actions.erase(surface);
		panels.erase(found);
		return true;
	}
	return type == "surface_size";
}

bool Bots::setWorld(const Json::Value &msg)
{
	if (!msg["rev"].isIntegral() || !isList(msg["bots"], 16) || !isList(msg["jobs"], 48) ||
			!isList(msg["projects"], 32) ||
			(!msg["settings"].isNull() && !msg["settings"].isObject()))
		return false;
	world = compact(msg);
	names.clear();
	for (const auto &bot : msg["bots"])
		if (isWhole(bot["surface"]) && bot["name"].isString())
			names[bot["surface"].asUInt()] = bot["name"].asString();
	session.game->sendInventoryFields("blockyos:agent", {{"json", world}});
	return true;
}

bool Bots::fromGame(const Json::Value &msg)
{
	const auto &type = msg["type"];
	if (type == "ready") {
		if (!world.empty())
			session.game->sendInventoryFields("blockyos:agent", {{"json", world}});
		return true;
	}
	if (type == "characters") {
		if (!isList(msg["objects"], 64))
			return true;
		characters.clear();
		for (const auto &item : msg["objects"])
			if (isWhole(item["object"]) && item["object"].asUInt() <= U16_MAX && isWhole(item["surface"]))
				characters[item["object"].asUInt()] = item["surface"].asUInt();
		return true;
	}
	if (type == "place") {
		static const std::set<std::string> kinds = {"board", "library", "bench", "building", "home"};
		const auto &id = msg["id"];
		if (!msg["kind"].isString() || !kinds.count(msg["kind"].asString()) ||
				!(id.isNull() || (id.isString() && id.asString().size() <= 128)) || !takePress())
			return true;
		Json::Value out;
		out["type"] = "place";
		out["kind"] = msg["kind"];
		out["id"] = id;
		session.sendMessage(compact(out));
		return true;
	}
	if (type != "talk" && type != "stop")
		return false;
	const auto found = isWhole(msg["surface"]) ? panels.find(msg["surface"].asUInt()) : panels.end();
	if (found == panels.end() || !found->second.bot)
		return true;
	if (type == "stop")
		session.sendMessage(R"({"type":"agent_stop","surface":)" + to_string(found->first) + "}");
	else if (Clock::now() - session.right_click <= std::chrono::milliseconds(500) && takePress())
		open(found->first);
	return true;
}

bool Bots::takePress()
{
	if (shown || !session.active || isMenuActive() ||
			Clock::now() - pressed > std::chrono::milliseconds(500))
		return false;
	pressed = session.right_click = {};
	return true;
}

// The panel ---------------------------------------------------------------

core::rect<s32> Bots::layout() const
{
	const auto screen = session.driver->getScreenSize();
	const float unit = RenderingEngine::getDisplayDensity();
	const int sw = screen.Width, sh = screen.Height;
	const int w = std::min<int>(sw - 48 * unit, std::clamp<int>(sw * 0.78f, 900 * unit, 1240 * unit));
	const int h = std::min<int>(sh - 72 * unit, 980 * unit);
	if (w < 64 || h < 64)
		return {0, 0, 64, 64};
	const int x = (sw - w) / 2, y = (sh - h) / 2;
	return {x, y, x + w, y + h};
}

bool Bots::askSize(u32 surface)
{
	const auto size = layout().getSize();
	Json::Value msg;
	msg["type"] = "resize";
	msg["surface"] = surface;
	msg["width"] = size.Width;
	msg["height"] = size.Height;
	msg["scale"] = std::round(RenderingEngine::getDisplayDensity() * 100) / 100;
	return session.sendMessage(compact(msg));
}

void Bots::open(u32 surface)
{
	shown = surface;
	confirmed = false;
	deadline = Clock::now() + std::chrono::seconds(8);
	place = layout();
	// A key that is still down belongs to the world.
	spent.insert(held.begin(), held.end());
	pointer.reset();
	pointer_inside = false;
	scroll_x = scroll_y = 0;
	session.input->clear();
	session.sendMessage(R"({"type":"focus","surface":)" + to_string(surface) +
			R"(,"request":)" + to_string(++session.focus_request) + "}");
}

void Bots::confirm()
{
	confirmed = true;
	session.device->setTextInputArea(&place);
	// The host may open a panel while the person is in another app.
	if (auto *cursor = session.device->getCursorControl(); cursor && session.device->isWindowFocused())
		cursor->setPosition(place.getCenter());
	pointer = place.getCenter();
	actionstream << "BlockyOS panel open on surface " << shown << std::endl;
}

void Bots::close(bool tell_host)
{
	if (!shown)
		return;
	if (tell_host)
		release();
	session.device->setTextInputArea(nullptr);
	sent_keys.clear();
	sent_buttons.clear();
	shown = 0;
	confirmed = false;
	spent.insert(held.begin(), held.end());
	session.input->clear();
	if (tell_host)
		session.sendMessage(R"({"type":"focus","surface":null})");
	actionstream << "BlockyOS panel closed" << std::endl;
}

// Let go of everything the panel saw go down.
void Bots::release()
{
	for (int code : std::exchange(sent_keys, {}))
		session.sendMessage(R"({"type":"key","keycode":)" + to_string(code) + R"(,"state":"released"})");
	for (int code : std::exchange(sent_buttons, {}))
		sendButton(code, false);
}

void Bots::sendButton(int code, bool down)
{
	session.sendMessage(R"({"type":"pointer_button","surface":)" + to_string(shown) +
			R"(,"button":)" + to_string(code) + R"(,"state":")" + (down ? "pressed" : "released") + "\"}");
}

bool Bots::flushPointer()
{
	Json::Value msg;
	msg["surface"] = shown;
	if (pointer) {
		msg["type"] = "pointer_motion";
		msg["x"] = pointer->X - place.UpperLeftCorner.X;
		msg["y"] = pointer->Y - place.UpperLeftCorner.Y;
		pointer.reset();
		if (!session.sendMessage(compact(msg)))
			return false;
	}
	if (scroll_x != 0 || scroll_y != 0) {
		Json::Value scroll;
		scroll["type"] = "pointer_axis";
		scroll["surface"] = shown;
		scroll["horizontal"] = std::exchange(scroll_x, 0);
		scroll["vertical"] = std::exchange(scroll_y, 0);
		return session.sendMessage(compact(scroll));
	}
	return true;
}

void Bots::panelMouse(const SEvent::SMouseInput &mouse)
{
	const v2s32 at(mouse.X, mouse.Y);
	const bool inside = place.isPointInside(at);
	int code = 0;
	switch (mouse.Event) {
	case EMIE_MOUSE_MOVED:
		// The host hears about leaving, and about all of a drag.
		if (inside || pointer_inside || !sent_buttons.empty())
			pointer = at;
		pointer_inside = inside;
		return;
	case EMIE_MOUSE_WHEEL:
	case EMIE_MOUSE_WHEEL_SIDEWAYS: {
		if (!inside)
			return;
		// SDL reports a trackpad in tenths of a point and a wheel in whole
		// clicks. Only a trackpad produces fractions.
		const auto now = Clock::now();
		if (mouse.Wheel != std::round(mouse.Wheel))
			fine_scroll = now;
		const float points = now - fine_scroll < std::chrono::seconds(1) ? 10 : 40;
		const float moved = mouse.Wheel * points * RenderingEngine::getDisplayDensity();
		if (mouse.Event == EMIE_MOUSE_WHEEL)
			scroll_y -= moved; // Away from the person is up.
		else
			scroll_x += moved;
		return;
	}
	case EMIE_LMOUSE_PRESSED_DOWN:
	case EMIE_LMOUSE_LEFT_UP:
		code = BTN_LEFT;
		break;
	case EMIE_RMOUSE_PRESSED_DOWN:
	case EMIE_RMOUSE_LEFT_UP:
		code = BTN_RIGHT;
		break;
	case EMIE_MMOUSE_PRESSED_DOWN:
	case EMIE_MMOUSE_LEFT_UP:
		code = BTN_MIDDLE;
		break;
	case EMIE_XMOUSE_PRESSED_DOWN:
	case EMIE_XMOUSE_LEFT_UP:
		code = mouse.Button == SDL_BUTTON_X1 ? BTN_SIDE : BTN_EXTRA;
		break;
	default: // Double clicks follow an ordinary press.
		return;
	}
	const bool down = mouse.Event <= EMIE_XMOUSE_PRESSED_DOWN;
	if (down ? !inside : !sent_buttons.count(code))
		return;
	pointer = at;
	if (!flushPointer())
		return;
	if (down)
		sent_buttons.insert(code);
	else
		sent_buttons.erase(code);
	sendButton(code, down);
}

void Bots::panelKey(u32 scancode, bool down)
{
	constexpr u32 KEYPAD_ENTER = 88;
	const int code = scancode == KEYPAD_ENTER ? KEY_KPENTER : evdev(scancode);
	if (!code || (!down && !sent_keys.erase(code)))
		return;
	if (down)
		sent_keys.insert(code);
	if (flushPointer())
		session.sendMessage(R"({"type":"key","keycode":)" + to_string(code) +
				R"(,"state":")" + (down ? "pressed" : "released") + "\"}");
}

bool Bots::heldCommand() const
{
	return held.count(LEFT_SUPER) || held.count(RIGHT_SUPER) ||
			held.count(LEFT_CTRL) || held.count(RIGHT_CTRL);
}

// Input -------------------------------------------------------------------

bool Bots::onEvent(const SEvent &event)
{
	const bool keyboard = event.EventType == EET_KEY_INPUT_EVENT;
	const u32 scancode = keyboard ? event.KeyInput.SystemKeyCode : 0;
	const KeyPressEvent press(event);
	const bool down = press && press.isPressed();
	bool repeat = false;

	// SDL lets go of every key when the window loses focus.
	if (talking && press && !down && press.key == talking->key)
		talk(session.device->isWindowFocused() ? "stop" : "cancel");
	if (keyboard) {
		if (down) {
			repeat = !held.insert(scancode).second;
			typed_key = !spent.count(scancode);
			if (spent.count(scancode))
				return true;
		} else {
			held.erase(scancode);
			if (spent.erase(scancode))
				return true;
		}
	}
	if (!session.active)
		return false;

	if (shown) {
		if (event.EventType == EET_MOUSE_INPUT_EVENT) {
			if (confirmed)
				panelMouse(event.MouseInput);
			return true;
		}
		if (event.EventType == EET_STRING_INPUT_EVENT) {
			// Command+V is a key, even if the system also makes a "v" of it.
			if (!confirmed || !typed_key || heldCommand())
				return true;
			std::wstring text;
			for (const wchar_t *c = event.StringInput.Str->c_str(); *c; ++c)
				if (*c >= 32 && *c != 127)
					text += *c;
			if (text.empty() || !flushPointer())
				return true;
			Json::Value msg;
			msg["type"] = "text";
			msg["surface"] = shown;
			msg["text"] = wide_to_utf8(text);
			session.sendMessage(compact(msg));
			return true;
		}
		if (!keyboard)
			return false;
		if (evdev(scancode) == KEY_ESC) {
			if (down)
				close();
		} else if (confirmed) {
			panelKey(scancode, down);
		}
		return true;
	}

	if (!down || repeat)
		return false;
	const bool escape = keyboard && evdev(scancode) == KEY_ESC;
	if (escape && talking) {
		talk("cancel");
		spent.insert(scancode);
		return true;
	}
	const bool enter = keyboard && evdev(scancode) == KEY_ENTER;
	if (enter || keySettingHasMatch("keymap_place", press.key)) {
		pressed = Clock::now();
		if (session.chest) {
			spent.insert(held.begin(), held.end());
			session.open_chest = true;
			session.input->clear();
			return true;
		}
		// Enter also talks to a character.
		session.use_character = enter && session.talk_target;
		return enter;
	}
	if (held.count(LEFT_SUPER) || held.count(RIGHT_SUPER))
		return false;
	const bool talk_key = keySettingHasMatch("keymap_blockyos_talk", press.key);
	if (!talk_key && !keySettingHasMatch("keymap_blockyos_next", press.key))
		return false;
	if (keyboard)
		spent.insert(scancode);
	if (!connected)
		return true;
	if (!talk_key) {
		session.sendMessage(R"({"type":"next"})");
	} else if (!talking) {
		const u32 surface = aimedAt();
		talking = Talking{press.key, surface ? to_string(surface) : "null"};
		session.sendMessage(R"({"type":"voice","state":"start","surface":)" + talking->surface + "}");
	}
	return true;
}

void Bots::talk(const char *state)
{
	const auto surface = std::exchange(talking, std::nullopt)->surface;
	session.sendMessage(std::string(R"({"type":"voice","state":")") + state +
			R"(","surface":)" + surface + "}");
}

// The bot under the crosshair, or else the nearest one in view.
u32 Bots::aimedAt() const
{
	auto &env = session.game->getEnv();
	const auto *camera = session.game->getCamera();
	if (!camera)
		return 0;
	const v3f eye = camera->getPosition();
	const v3f ahead = camera->getDirection().normalize();
	const v3f right = v3f(0, 1, 0).crossProduct(ahead).normalize();
	const v3f up = ahead.crossProduct(right);
	const float across = std::tan(camera->getFovX() / 2), above = std::tan(camera->getFovY() / 2);
	const v3f person = env.getLocalPlayer()->getPosition();
	u32 best = 0;
	float nearest = TALK_RANGE, aimed = TALK_RANGE;
	for (const auto &[id, surface] : characters) {
		auto *object = dynamic_cast<GenericCAO *>(env.getActiveObject(id));
		const auto panel = panels.find(surface);
		aabb3f box{{0, 0, 0}};
		if (panel == panels.end() || !panel->second.bot || !Workstation::isCharacter(object) ||
				!object->getSelectionBox(&box))
			continue;
		const v3f at = object->getPosition();
		const float away = person.getDistanceFrom(at);
		const v3f body = at + box.getCenter(), head(body.X, at.Y + box.MaxEdge.Y * 0.9f, body.Z);
		if (away > TALK_RANGE || (!canSee(env.getClientMap(), eye, head) &&
				!canSee(env.getClientMap(), eye, body)))
			continue;
		v3f hit, normal;
		box.MinEdge += at;
		box.MaxEdge += at;
		if (boxLineCollision(box, eye, ahead * (TALK_RANGE + 5 * BS), &hit, &normal)) {
			if (away <= aimed) {
				aimed = away;
				nearest = -1; // Nobody beside the crosshair counts now.
				best = surface;
			}
			continue;
		}
		const v3f to = body - eye;
		const float depth = to.dotProduct(ahead);
		if (depth > 0 && std::fabs(to.dotProduct(right)) <= depth * across &&
				std::fabs(to.dotProduct(up)) <= depth * above && away <= nearest) {
			nearest = away;
			best = surface;
		}
	}
	return best;
}

void Bots::step(bool menus_closed)
{
	no_menu = menus_closed;
	const bool focused = session.device->isWindowFocused();
	if (!focused) {
		held.clear();
		spent.clear();
		if (shown)
			release();
	}
	if (talking && !session.active)
		talk("cancel");
	if (shown && (!no_menu || (!confirmed && Clock::now() >= deadline)))
		close();
	const auto now = Clock::now();
	const auto wanted = layout();
	if (wanted != place) {
		place = wanted;
		place_changed = now;
		if (confirmed)
			session.device->setTextInputArea(&place);
	}
	// Dragging the window edge would ask for a new size on every frame.
	if (connected && asked != place.getSize() && now - place_changed > std::chrono::milliseconds(150)) {
		asked = place.getSize();
		for (const auto &[surface, panel] : std::map<u32, Panel>(panels))
			if (!askSize(surface))
				return;
	}
	if (shown) {
		if (confirmed)
			flushPointer();
		session.input->clear();
	}
}
