// SPDX-License-Identifier: MIT
// Copyright (c) 2026 BlockyOS contributors

#pragma once

#include <IrrlichtDevice.h>
#include <ITexture.h>
#include "irrlichttypes_bloated.h"
#include <chrono>
#include <optional>
#include <string>
#include <vector>

class InputHandler;
struct PointedThing;
class Client;
namespace Json { class Value; }

// Two fixed Linux workstations share a single keyboard focus.
// The lifetime of this receiver is strictly inside Game::run.
class Workstation final : public IEventReceiver
{
public:
	Workstation(IrrlichtDevice *device, InputHandler *input);
	~Workstation() override;
	bool OnEvent(const SEvent &event) override;
	void step(bool active);
	bool capturesInput() const { return mode != Mode::Walking; }
	void updateTarget(Client *client, const PointedThing &pointed);
	void drawBlock(v3s16 offset);
	void drawFocused();
	static std::string pauseForm();

private:
	enum class Mode { Walking, Starting, Pending, Typing };
	using Clock = std::chrono::steady_clock;
	IrrlichtDevice *device;
	IEventReceiver *previous;
	InputHandler *input;
	video::IVideoDriver *driver;
	struct Station {
		v3s16 anchor;
		const char *node;
		const char *socket;
		const char *role;
		video::ITexture *texture = nullptr;
		u32 surface = 0;
		bool visible = false;
	};
	Station stations[2] = {
		{{2, 1, 3}, "blockyos:app_block_placeholder", "terminal.sock", "terminal"},
		{{1, 1, 3}, "blockyos:agent", "agent.sock", "agent"},
	};
	std::optional<v3s16> chest;
	bool open_chest = false;
	void showChest(Client *client, v3s16 position);
	Station *targeted = nullptr;
	Station *selected = nullptr;
	int fd = -1;
	bool ready = false;
	bool active = false;
	Mode mode = Mode::Walking;
	u64 focus_request = 0;
	Clock::time_point deadline{};
	std::vector<char> buffer;
	size_t received = 0;

	void resetSurface(Station &station);
	void drawStation(const Station &station, v3s16 offset);
	void disconnect();
	void leave();
	void focus();
	bool sendMessage(const std::string &json);
	bool receive();
	bool handle(const Json::Value &msg, const char *pixels, u32 size);
	bool upload(Station &station, const Json::Value &msg, const char *pixels, u32 size);
};
