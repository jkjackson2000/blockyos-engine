// SPDX-License-Identifier: MIT
#pragma once

#include "server.h"
#include <cstdlib>
#include <cstring>

// Reserved character messages share the forms transport, never its UI state.
inline bool isAgentSession(const Server &server)
{
#if ((defined(__linux__) && !defined(__ANDROID__)) || defined(__APPLE__)) && !defined(SERVER)
	const char *session = std::getenv("BLOCKYOS_SESSION");
	return session && !std::strcmp(session, "1") && server.isSingleplayer() &&
			server.getGameSpec()->id == "blockyos";
#else
	return false;
#endif
}
