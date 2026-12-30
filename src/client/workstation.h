// SPDX-License-Identifier: MIT
// Copyright (c) 2026 BlockyOS contributors

#pragma once

#include <IrrlichtDevice.h>
#include <ITexture.h>
#include "irrlichttypes_bloated.h"
#include "util/pointedthing.h"
#include <chrono>
#include <optional>
#include <deque>
#include <map>
#include <set>
#include <memory>
#include <string>
#include <vector>

class InputHandler;
class GenericCAO;
class Client;
class Bots;
class BridgeReader;
namespace Json { class Value; }

// The code the bridge uses for a USB HID scancode, or zero.
int evdev(u32 scan);

std::string compact(const Json::Value &value);

// Linux app blocks share a single keyboard focus. With BLOCKYOS_BOTS=1 the
// same connection carries T3 Code bots instead, and Bots takes over.
// The lifetime of this receiver is strictly inside Game::run.
class Workstation final : public IEventReceiver
{
	friend class Bots;
public:
	Workstation(IrrlichtDevice *device, InputHandler *input, Client *client);
	void agentResult(const std::string &body);
	~Workstation() override;
	bool OnEvent(const SEvent &event) override;
	void step(bool active);
	// A person needs a normal cursor for this.
	bool wantsCursor() const;
	bool usesBots() const { return bots != nullptr; }
	bool capturesInput() const
	{
		if (bots)
			return wantsCursor();
#ifdef BLOCKYOS_AGENT_APPS
		if (permission)
			return true;
#endif
		return closing || palette || mode != Mode::Walking;
	}
	void updateTarget(Client *client, const PointedThing &pointed);
	void usedObject(const GenericCAO *object);
	// True if a local dig must not go ahead. Asks to close a running app.
	bool guardDig(Client *client, v3s16 pos);
	void drawBlock(v3s16 offset);
	void drawFocused();
	std::string pauseForm() const;

private:
	enum class Mode { Walking, Starting, Pending, Typing };
	using Clock = std::chrono::steady_clock;
	IrrlichtDevice *device;
	IEventReceiver *previous;
	InputHandler *input;
	video::IVideoDriver *driver;
	std::unique_ptr<Bots> bots;
	struct Station {
		v3s16 anchor;
		std::string node;
		const char *socket;
		std::string role;
		u8 dir = 0;
		video::ITexture *texture = nullptr;
		u32 surface = 0;
		bool visible = false;
		bool agent_primary = false;
		// The world lost this block while its app was running.
		bool lost = false;
#ifdef BLOCKYOS_AGENT_APPS
		bool private_browser = false;
#endif
		// Launched, but its first window has not arrived.
		std::chrono::steady_clock::time_point opening{};
		v2s32 layout_size{};
		bool save_requested = false;
	};
	Client *game;
	bool agents = false;
#ifdef BLOCKYOS_AGENT_APPS
	struct Permission {
		u64 request;
		u32 agent, surface;
		std::string who, app;
		bool own = false;
		int allow = 0;
		Clock::time_point visible{}, arm_start{}, holding{};
		Clock::duration held{};
		bool mouse = false;
		int over_allow = 0, entered = 0, last_move = -1;

		void restart(Clock::time_point now)
		{
			arm_start = now;
			holding = {};
			allow = 0;
			mouse = false;
			last_move = -1;
			entered = 0;
		}
		core::rect<s32> cancel_box{}, allow_box{}, always_box{};

		bool ready(Clock::time_point now) const
		{
			return visible != Clock::time_point{} &&
					now - arm_start >= std::chrono::milliseconds(1250);
		}
	};
	u32 mouse_buttons = 0;
	bool app_access = false, app_active = false, app_busy = false;
	std::optional<Permission> permission;
	std::map<u32, Permission> grants;
	std::map<u64, Permission> waiting;
	bool busyForPermission() const;
	bool appMessage(const Json::Value &msg);
	void answerPermission(bool allow);
	std::optional<v3s16> browserBlock(u32 agent);
	void drawNormal();
	void drawPermission();
	void drawAccess();
#endif
	std::optional<PointedThing> talk_target;
	bool use_character = false;
	Clock::time_point right_click{};
	struct PendingAction {
		u64 request;
		std::string action;
	};
	std::map<u32, PendingAction> actions;
	void character(const Station &station, bool spawn);
	bool agentRequest(u32 surface, const Json::Value &msg);
	std::deque<Station> stations = {
		{{2, 1, 3}, "blockyos:app_block_placeholder", "terminal.sock", "terminal"},
		{{1, 1, 3}, "blockyos:agent", "agent.sock", "agent"},
	};
	// Valid surfaces beyond the display limit still need frame acknowledgements.
	std::map<u32, bool> unplaced; // surface ID -> owns agent requests
	std::map<std::string, std::string> catalog;
	std::optional<v3s16> screen;
	bool pick_app = false;
	// Keys held when a menu opened. Letting go must not choose from it.
	std::set<u32> held_keys, menu_keys;
	// A free block the player is digging, or has just dug.
	std::optional<v3s16> dug;
	std::chrono::steady_clock::time_point dug_until{};
	struct Choice {
		v3s16 pos;
		std::string node;
		std::string app;
	};
	std::shared_ptr<Choice> choice;
	void showApps(Client *client, v3s16 pos, const std::string &node);
	Station *addStation(v3s16 pos, const std::string &node, const std::string &app);
	void activate(const Choice &launch);
	void openStation(Station &station);
	struct Row {
		std::string title, keys, app;
		bool settings = false;
	};
	bool palette = false, super = false, guide = false;
	std::vector<Row> rows;
	struct Destination {
		v3s16 pos;
		std::string node, label, status;
		u32 surface;
	};
	std::vector<Destination> blocks;
	size_t block_cursor = 0;
	std::string block_app;
	bool choose_block = false, launcher_start = false;
	void listBlocks(Client *client, const std::string &app);
	Station *occupant(v3s16 pos);
	std::string query, message, pending_app;
	size_t cursor = 0;
	void listCommands(bool exact = false);
	static std::string binding(const std::string &setting, bool keyboard_only = false);
	static bool isScreen(const std::string &name);
	static bool isCharacter(const GenericCAO *object);
	bool shortcut(const SEvent &event, int code);
	void launchShortcut(Client *client, const std::string &app);
	void drawPalette();
	Station *closing = nullptr;
	bool resume_on_cancel = false;
	int close_choice = 0;
	bool close_block = false;
	void promptClose(Station &station, bool block = false);
	void closeKey(int code, bool shift);
	void drawClose();
	std::vector<Station *> windows();
	std::vector<std::string> order;
	bool tiled = false;
	bool manual_order = false;
	void arrange(int key);
	void drawWindows();
	int cursor_x = -1, cursor_y = -1;
	std::optional<v3s16> chest;
	bool open_chest = false;
	void showChest(Client *client, v3s16 position);
	Station *targeted = nullptr;
	Station *selected = nullptr;
	int fd = -1;
	bool ready = false;
	// The compositor lists running apps before the first catalog.
	bool synced = false;
	bool active = false;
	Mode mode = Mode::Walking;
	u64 focus_request = 0;
	Clock::time_point deadline{};
	std::vector<char> buffer;
	size_t received = 0;
	// Only used for bots, with the messages the host has not taken yet.
	std::unique_ptr<BridgeReader> reader;
	std::string outbox;

	void resetSurface(Station &station);
	void drawStation(const Station &station, v3s16 offset);
	void disconnect();
	void leave();
	void focus();
	bool sendMessage(const std::string &json);
	bool flush();
	bool receive();
	bool receive(const char *header, size_t length, const char *payload, u32 size);
	bool handle(const Json::Value &msg, const char *pixels, u32 size);
	// Without a texture this only checks the frame.
	bool upload(video::ITexture **texture, u32 surface, const Json::Value &msg,
			const char *pixels, u32 size);
};
