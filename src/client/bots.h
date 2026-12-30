// SPDX-License-Identifier: MIT
// Copyright (c) 2026 BlockyOS contributors
#pragma once

#include "irrlichttypes_bloated.h"
#include "client/keycode.h"
#include <IEventReceiver.h>
#include <ITexture.h>
#include <chrono>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

class Client;
class GenericCAO;
class Workstation;
namespace Json { class Value; }

// Bridge version 4 (jkjackson2000/blockyos docs/mac-app.md). The host owns the
// bots and draws their conversations. This shows its panels over the world,
// sends it input, and draws the on-screen notes. Workstation owns the socket.
class Bots
{
public:
	explicit Bots(Workstation &session) : session(session) {}

	// False breaks the connection.
	bool handle(const Json::Value &msg, const char *pixels, u32 size);
	// True if the message was not about a world tool.
	bool fromGame(const Json::Value &msg);
	// True if the game must not see the event.
	bool onEvent(const SEvent &event);
	void step(bool no_menu);
	void draw();
	void reset();
	bool isOpen() const { return shown != 0; }

private:
	using Clock = std::chrono::steady_clock;

	struct Panel {
		bool bot = false;
		video::ITexture *texture = nullptr;
	};
	struct Need {
		std::string name, text;
	};
	struct Note {
		std::string id, name, text;
	};
	struct Voice {
		enum class State { Off, Listening, Transcribing } state = State::Off;
		std::string name, text;
		float level = 0;
	};

	Workstation &session;
	bool connected = false;
	bool no_menu = true;
	std::map<u32, Panel> panels;

	// The panel on screen, or zero. It takes input once the host confirms.
	u32 shown = 0;
	bool confirmed = false;
	Clock::time_point deadline{};
	void open(u32 surface);
	void close(bool tell_host = true);
	void confirm();
	void release();

	// Where the panel goes, in pixels. The host draws at exactly this size.
	core::rect<s32> place{};
	core::dimension2d<s32> asked{};
	Clock::time_point place_changed{};
	core::rect<s32> layout() const;
	bool askSize(u32 surface);

	std::set<u32> held; // keys down, by scancode
	std::set<u32> spent; // held keys that already did something
	bool typed_key = true; // the last key pressed may produce text
	std::set<int> sent_keys, sent_buttons;
	std::optional<v2s32> pointer; // not sent yet
	bool pointer_inside = false;
	float scroll_x = 0, scroll_y = 0;
	Clock::time_point fine_scroll{};
	bool heldCommand() const;
	bool flushPointer();
	void panelKey(u32 scancode, bool down);
	void panelMouse(const SEvent::SMouseInput &mouse);
	void sendButton(int code, bool down);

	// The last real press of a use key, until something opens because of it.
	Clock::time_point pressed{};
	bool takePress();

	struct Talking {
		KeyPress key;
		std::string surface; // JSON
	};
	std::optional<Talking> talking;
	void talk(const char *state);
	// Which object is which bot. Only the game knows.
	std::map<u16, u32> characters;
	u32 aimedAt() const;

	std::string world; // the latest world_state
	std::map<u32, std::string> names;
	bool setWorld(const Json::Value &msg);
	std::string nameOf(u32 surface) const;

	std::vector<Need> needs;
	std::vector<Note> notes;
	std::map<std::string, Clock::time_point> note_shown;
	Voice voice;
	std::vector<float> levels;
	float level = 0;
	Clock::time_point level_time{};
	bool setHud(const Json::Value &msg);
	void drawPanel();
	void drawNotes();
	void drawNeeds();
	void drawVoice();
};
