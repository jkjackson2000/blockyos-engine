// SPDX-License-Identifier: MIT
// Copyright (c) 2026 BlockyOS contributors
#pragma once

#include "irrlichttypes.h"
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

// Reads bridge messages on its own thread. The sender's socket buffer on macOS
// holds 8 KB, so a panel of several megabytes takes about a thousand turns,
// and the game only has one turn per frame.
class BridgeReader
{
public:
	struct Message {
		std::string header;
		std::unique_ptr<char[]> payload;
		u32 size = 0, room = 0;
	};

	// Does not own the socket. Destroy this before closing it.
	explicit BridgeReader(int fd);
	~BridgeReader();

	std::optional<Message> next();
	// Keep the memory of a large payload for the next one.
	void recycle(Message &&message);
	// False once the connection has ended and every message was taken.
	bool open();

private:
	bool fill(char *to, size_t size);
	bool read(Message &message);
	void run();

	const int fd;
	std::mutex mutex;
	std::condition_variable changed;
	std::deque<Message> queue;
	size_t queued = 0; // bytes
	Message spare;
	bool ended = false, stopping = false;
	std::thread thread;
};
