// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file mcp_runtime.h
/// @brief Connects ServiceGateway (MCP + Hibiki Bridge v1) to a live agi::Context on the wx GUI
///        thread with deadlock-free bounded main-thread marshalling and zero-popup execution.

#pragma once

#include <cstdint>
#include <string>

namespace agi { struct Context; }

namespace hibiki {

struct ServiceCliOverrides {
	bool mcp_stdio = false;
	bool force_enable_mcp = false;
	bool force_enable_bridge = false;
	bool headless = false;
	uint16_t port_override = 0;
	std::string target_instance_id;
};

/// Attach the singleton Hibiki ServiceGateway to the primary project context and auto-start
/// if enabled in options or CLI flags. Automatically hooks ContextExt shutdown.
void AttachServiceHost(agi::Context *context, ServiceCliOverrides const& cli = {});

/// Gracefully stop HTTP/Pipe listeners, reject pending RPCs, and unregister from instances.json.
/// Must be called before the wxWidgets event loop finishes teardown.
void ShutdownServiceHost();

/// Restart or re-apply service state after user toggles MCP/Bridge options.
void RefreshServiceHostFromOptions(agi::Context *context);

/// Return active bound loopback HTTP port if ServiceGateway is running, else 0.
uint16_t GetActiveServicePort();

/// Register MCP & Bridge UI toggle / copy-config / status commands.
void InitServiceCommands();

} // namespace hibiki
