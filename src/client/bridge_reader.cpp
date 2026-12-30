// SPDX-License-Identifier: MIT
// Copyright (c) 2026 BlockyOS contributors

#include "bridge_reader.h"
#include "threading/thread.h"
#include <cerrno>
#include <cstring>
#include <poll.h>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif
#include <sys/socket.h>
#include <utility>

namespace {
constexpr size_t MAX_QUEUED = 128 * 1024 * 1024;

u32 readLE(const unsigned char *b)
{
	return u32(b[0]) | u32(b[1]) << 8 | u32(b[2]) << 16 | u32(b[3]) << 24;
}
}

BridgeReader::BridgeReader(int fd) : fd(fd), thread([this] { run(); }) {}

BridgeReader::~BridgeReader()
{
	{
		std::lock_guard lock(mutex);
		stopping = true;
	}
	changed.notify_all();
	shutdown(fd, SHUT_RDWR); // wakes poll()
	thread.join();
}

std::optional<BridgeReader::Message> BridgeReader::next()
{
	std::lock_guard lock(mutex);
	if (queue.empty())
		return std::nullopt;
	auto message = std::move(queue.front());
	queue.pop_front();
	queued -= message.size;
	changed.notify_all();
	return message;
}

void BridgeReader::recycle(Message &&message)
{
	std::lock_guard lock(mutex);
	if (message.room > spare.room)
		spare = std::move(message);
}

bool BridgeReader::open()
{
	std::lock_guard lock(mutex);
	return !ended || !queue.empty();
}

bool BridgeReader::fill(char *to, size_t size)
{
	while (size) {
		const ssize_t count = recv(fd, to, size, 0);
		if (count > 0) {
			to += count;
			size -= count;
		} else if (count < 0 && errno == EAGAIN) {
			pollfd wait{fd, POLLIN, 0};
			poll(&wait, 1, -1);
		} else if (count == 0 || errno != EINTR) {
			return false;
		}
	}
	return true;
}

bool BridgeReader::read(Message &message)
{
	unsigned char prefix[8];
	if (!fill(reinterpret_cast<char *>(prefix), sizeof(prefix)))
		return false;
	const u32 header = readLE(prefix), size = readLE(prefix + 4);
	if (!header || header > 65536 || size > 64 * 1024 * 1024)
		return false;
	{
		std::lock_guard lock(mutex);
		if (size && spare.room >= size)
			message = std::exchange(spare, {});
	}
	message.header.resize(header);
	message.size = size;
	if (message.room < size) {
		message.payload.reset(new char[size]); // not zeroed
		message.room = size;
	}
	return fill(message.header.data(), header) && fill(message.payload.get(), size);
}

void BridgeReader::run()
{
	Thread::setName("BridgeReader");
#ifdef __APPLE__
	// It wakes about a thousand times for one panel. On a busy Mac an ordinary
	// thread waits its turn each time.
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
	while (true) {
		Message message;
		const bool ok = read(message);
		std::unique_lock lock(mutex);
		if (!ok || stopping) {
			ended = true;
			return;
		}
		queued += message.size;
		queue.push_back(std::move(message));
		changed.wait(lock, [this] { return stopping || queued < MAX_QUEUED; });
	}
}
