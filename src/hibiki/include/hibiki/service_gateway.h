// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file service_gateway.h
/// @brief Multi-instance anti-collision gateway (instances.json + dynamic port + Bearer token),
///        Native MCP (JSON-RPC 2.0 Streamable HTTP + stdio bridge), and Hibiki Bridge v1 REST API
///        for Adobe After Effects, BAE (Better After Effects), Mocha Pro, and Blender.

#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace hibiki {

enum class PermissionTier : int {
	ReadOnly = 0,
	EditSubtitles = 1,
	FilesAndCommands = 2,
};

struct McpToolSpec {
	std::string name;
	std::string description;
	std::string input_schema_json; ///< JSON object string describing tool inputSchema
	PermissionTier required_tier = PermissionTier::ReadOnly;
};

struct McpResourceSpec {
	std::string uri;
	std::string name;
	std::string description;
	std::string mime_type = "application/json";
};

struct ServicePermissions {
	bool allow_edit = false;
	bool allow_files_and_commands = false;

	bool Permits(PermissionTier tier) const noexcept {
		if (tier == PermissionTier::ReadOnly) return true;
		if (tier == PermissionTier::EditSubtitles) return allow_edit || allow_files_and_commands;
		return allow_files_and_commands;
	}
};

struct InstanceRecord {
	uint64_t pid = 0;
	std::string instance_id;
	std::string pipe_name;
	std::string http_url;
	uint16_t port = 0;
	std::string token_path;
	std::string project_file;
	std::string video_file;
	int64_t started_unix_ms = 0;
};

/// Result returned by a tool or bridge callback (JSON string + optional error).
struct ActionResult {
	bool ok = true;
	int http_status = 200;
	int rpc_error_code = -32603;
	std::string error_message;
	std::string payload_json = "{}";
	/// Optional MCP image content (base64 PNG) attached alongside JSON text
	std::string image_base64;
	std::string image_mime = "image/png";

	static ActionResult Ok(std::string json_str) {
		ActionResult r;
		r.ok = true;
		r.payload_json = std::move(json_str);
		return r;
	}
	static ActionResult Fail(std::string msg, int http_code = 400, int rpc_code = -32602) {
		ActionResult r;
		r.ok = false;
		r.http_status = http_code;
		r.rpc_error_code = rpc_code;
		r.error_message = std::move(msg);
		return r;
	}
};

using ToolHandlerFn = std::function<ActionResult(std::string_view args_json)>;
using ResourceHandlerFn = std::function<ActionResult(std::string_view uri)>;
using PermissionProviderFn = std::function<ServicePermissions()>;
using BridgeHandlerFn = std::function<ActionResult(std::string_view method, std::string_view path, std::string_view body_json)>;

/// Generate or load a persistent 256-bit hex Bearer token in `state_dir / "mcp_token.txt"`.
std::string LoadOrCreateBearerToken(std::filesystem::path const& state_dir);

/// Check whether a process with `pid` is currently alive on this OS.
bool IsProcessAlive(uint64_t pid) noexcept;

/// Read live instances from `state_dir / "instances.json"`, pruning dead PIDs.
std::vector<InstanceRecord> ListLiveInstances(std::filesystem::path const& state_dir);

/// Register/update `record` atomically in `state_dir / "instances.json"`.
bool UpsertInstanceRecord(std::filesystem::path const& state_dir, InstanceRecord const& record);

/// Remove `instance_id` from `state_dir / "instances.json"`.
void RemoveInstanceRecord(std::filesystem::path const& state_dir, std::string const& instance_id);

/// Core MCP JSON-RPC 2.0 dispatcher + local HTTP server (`/mcp` + `/bridge/v1/*`) + Windows Named Pipe RPC.
class ServiceGateway {
public:
	ServiceGateway();
	~ServiceGateway();

	ServiceGateway(ServiceGateway const&) = delete;
	ServiceGateway& operator=(ServiceGateway const&) = delete;

	void RegisterTool(McpToolSpec spec, ToolHandlerFn handler);
	void RegisterResource(McpResourceSpec spec, ResourceHandlerFn handler);
	void SetPermissionProvider(PermissionProviderFn fn);
	void SetBridgeHandler(BridgeHandlerFn fn);

	/// Handle a single MCP JSON-RPC 2.0 request string synchronously (used by HTTP, Pipe, stdio & tests).
	/// Returns empty optional for JSON-RPC notifications (no `id`).
	std::optional<std::string> HandleMcpJsonRpc(std::string_view request_json) const;

	/// Start local 127.0.0.1 HTTP server (with automatic port fallback starting from `preferred_port`)
	/// and Windows Named Pipe server, registering in `state_dir / "instances.json"`.
	bool Start(
		std::filesystem::path const& state_dir,
		uint16_t preferred_port,
		std::string bearer_token,
		bool enable_mcp,
		bool enable_bridge);

	void UpdateInstanceMetadata(std::string project_file, std::string video_file);
	void Stop();

	bool IsRunning() const noexcept;
	uint16_t BoundPort() const noexcept;
	std::string InstanceId() const;
	std::string PipeName() const;
	std::string BearerToken() const;
	std::string HttpBaseUrl() const;
	size_t ToolCount() const noexcept;

	/// Generate a ready-to-paste MCP client JSON config snippet (stdio + HTTP options).
	std::string BuildMcpClientConfigJson(std::string const& exe_path) const;

private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
};

/// Forward a single MCP JSON-RPC request to a running GUI instance over Windows Named Pipe (or localhost HTTP).
std::optional<std::string> ForwardMcpJsonRpcToInstance(
	InstanceRecord const& target,
	std::string const& bearer_token,
	std::string_view request_json);

/// Run the blocking `--mcp-stdio` stdin/stdout JSON-RPC proxy loop against an active GUI instance
/// (or a local in-process ServiceGateway when `local_fallback` is provided).
int RunMcpStdioLoop(
	std::filesystem::path const& state_dir,
	std::string const& preferred_instance_id = "",
	ServiceGateway const* local_fallback = nullptr);

} // namespace hibiki
