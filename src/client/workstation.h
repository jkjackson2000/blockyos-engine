// SPDX-License-Identifier: MIT
// Copyright (c) 2026 BlockyOS contributors

#pragma once

#include <IrrlichtDevice.h>
#include <ITexture.h>
#include "irrlichttypes_bloated.h"
#include <chrono>
#include <string>
#include <vector>

class InputHandler;
struct PointedThing;
class Client;
namespace Json { class Value; }

// One local workstation for the Linux nested-session experiment (#26).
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

private:
	enum class Mode { Walking, Starting, Pending, Typing };
	using Clock = std::chrono::steady_clock;
	IrrlichtDevice *device;
	IEventReceiver *previous;
	InputHandler *input;
	video::IVideoDriver *driver;
	video::ITexture *texture = nullptr;
	int fd = -1;
	bool ready = false;
	bool active = false;
	bool visible = false;
	bool targeted = false;
	Mode mode = Mode::Walking;
	Clock::time_point deadline{};
	u32 surface = 0;
	std::vector<char> buffer;
	size_t received = 0;

	void resetSurface();
	void disconnect();
	void leave();
	void focus();
	bool sendMessage(const std::string &json);
	bool receive();
	bool handle(const Json::Value &msg, const char *pixels, u32 size);
	bool upload(const Json::Value &msg, const char *pixels, u32 size);
};
