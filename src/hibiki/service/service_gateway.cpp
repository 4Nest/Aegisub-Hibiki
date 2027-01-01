// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/service_gateway.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#else
#include <csignal>
#include <unistd.h>
#endif

#include <httplib/httplib.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <random>
#include <sstream>
#include <thread>

namespace hibiki {

namespace {

using json = nlohmann::json;

uint64_t CurrentPid() noexcept {
#ifdef _WIN32
	return static_cast<uint64_t>(GetCurrentProcessId());
#else
	return static_cast<uint64_t>(getpid());
#endif
}

int64_t UnixNowMs() noexcept {
	using namespace std::chrono;
	return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::string GenerateRandomHexToken(size_t num_bytes = 32) {
	static constexpr char kHex[] = "0123456789abcdef";
	std::random_device rd;
	std::mt19937_64 gen(rd());
	std::uniform_int_distribution<unsigned int> dist(0, 255);
	std::string out;
	out.reserve(num_bytes * 2);
	for (size_t i = 0; i < num_bytes; ++i) {
		unsigned int const b = dist(gen);
		out.push_back(kHex[(b >> 4) & 0xF]);
		out.push_back(kHex[b & 0xF]);
	}
	return out;
}

bool ConstantTimeEquals(std::string_view a, std::string_view b) noexcept {
	if (a.size() != b.size()) return false;
	unsigned char diff = 0;
	for (size_t i = 0; i < a.size(); ++i) {
		diff |= static_cast<unsigned char>(a[i] ^ b[i]);
	}
	return diff == 0;
}

std::string TrimWhitespace(std::string_view s) {
	size_t b = 0;
	while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
	size_t e = s.size();
	while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
	return std::string(s.substr(b, e - b));
}

json InstanceToJson(InstanceRecord const& r) {
	return json{
		{"pid", r.pid},
		{"instance_id", r.instance_id},
		{"pipe_name", r.pipe_name},
		{"http_url", r.http_url},
		{"port", r.port},
		{"token_path", r.token_path},
		{"project_file", r.project_file},
		{"video_file", r.video_file},
		{"started_unix_ms", r.started_unix_ms},
	};
}

std::optional<InstanceRecord> InstanceFromJson(json const& j) {
	if (!j.is_object()) return std::nullopt;
	InstanceRecord r{};
	r.pid = j.value("pid", uint64_t{0});
	r.instance_id = j.value("instance_id", std::string{});
	r.pipe_name = j.value("pipe_name", std::string{});
	r.http_url = j.value("http_url", std::string{});
	r.port = static_cast<uint16_t>(j.value("port", 0));
	r.token_path = j.value("token_path", std::string{});
	r.project_file = j.value("project_file", std::string{});
	r.video_file = j.value("video_file", std::string{});
	r.started_unix_ms = j.value("started_unix_ms", int64_t{0});
	if (r.pid == 0 || r.instance_id.empty()) return std::nullopt;
	return r;
}

std::mutex g_registry_mutex;

void WriteInstancesFileAtomic(std::filesystem::path const& path, std::vector<InstanceRecord> const& recs) {
	std::error_code ec;
	std::filesystem::create_directories(path.parent_path(), ec);
	json root = json::object();
	root["schema"] = "hibiki-instances-v1";
	root["updated_unix_ms"] = UnixNowMs();
	json arr = json::array();
	for (auto const& r : recs) arr.push_back(InstanceToJson(r));
	root["instances"] = std::move(arr);

	auto tmp = path;
	tmp += ".tmp." + std::to_string(CurrentPid());
	{
		std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
		if (!ofs) return;
		ofs << root.dump(2) << "\n";
	}
	std::filesystem::rename(tmp, path, ec);
	if (ec) {
		std::filesystem::copy_file(tmp, path, std::filesystem::copy_options::overwrite_existing, ec);
		std::filesystem::remove(tmp, ec);
	}
}

json MakeRpcError(json const& id, int code, std::string const& msg) {
	return json{
		{"jsonrpc", "2.0"},
		{"id", id},
		{"error", {{"code", code}, {"message", msg}}}
	};
}

} // namespace

bool IsProcessAlive(uint64_t pid) noexcept {
	if (pid == 0) return false;
	if (pid == CurrentPid()) return true;
#ifdef _WIN32
	HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
	if (!h) return GetLastError() == ERROR_ACCESS_DENIED;
	DWORD code = 0;
	BOOL const ok = GetExitCodeProcess(h, &code);
	CloseHandle(h);
	return ok && (code == STILL_ACTIVE);
#else
	return kill(static_cast<pid_t>(pid), 0) == 0;
#endif
}

std::string LoadOrCreateBearerToken(std::filesystem::path const& state_dir) {
	std::error_code ec;
	std::filesystem::create_directories(state_dir, ec);
	auto const token_path = state_dir / "mcp_token.txt";
	{
		std::ifstream ifs(token_path, std::ios::binary);
		if (ifs) {
			std::string line;
			std::getline(ifs, line);
			line = TrimWhitespace(line);
			if (line.size() >= 16) return line;
		}
	}
	std::string const token = GenerateRandomHexToken(32);
	std::ofstream ofs(token_path, std::ios::binary | std::ios::trunc);
	if (ofs) ofs << token << "\n";
	return token;
}

std::vector<InstanceRecord> ListLiveInstances(std::filesystem::path const& state_dir) {
	std::lock_guard lock(g_registry_mutex);
	std::vector<InstanceRecord> live;
	auto const path = state_dir / "instances.json";
	std::ifstream ifs(path, std::ios::binary);
	if (!ifs) return live;

	try {
		json root = json::parse(ifs);
		if (root.contains("instances") && root["instances"].is_array()) {
			for (auto const& item : root["instances"]) {
				if (auto rec = InstanceFromJson(item)) {
					if (IsProcessAlive(rec->pid)) {
						live.push_back(std::move(*rec));
					}
				}
			}
		}
	} catch (...) {
	}
	return live;
}

bool UpsertInstanceRecord(std::filesystem::path const& state_dir, InstanceRecord const& record) {
	std::lock_guard lock(g_registry_mutex);
	auto const path = state_dir / "instances.json";
	std::vector<InstanceRecord> live;
	{
		std::ifstream ifs(path, std::ios::binary);
		if (ifs) {
			try {
				json root = json::parse(ifs);
				if (root.contains("instances") && root["instances"].is_array()) {
					for (auto const& item : root["instances"]) {
						if (auto rec = InstanceFromJson(item)) {
							if (rec->instance_id != record.instance_id && IsProcessAlive(rec->pid)) {
								live.push_back(std::move(*rec));
							}
						}
					}
				}
			} catch (...) {
			}
		}
	}
	live.push_back(record);
	WriteInstancesFileAtomic(path, live);
	return true;
}

void RemoveInstanceRecord(std::filesystem::path const& state_dir, std::string const& instance_id) {
	std::lock_guard lock(g_registry_mutex);
	auto const path = state_dir / "instances.json";
	std::vector<InstanceRecord> live;
	{
		std::ifstream ifs(path, std::ios::binary);
		if (!ifs) return;
		try {
			json root = json::parse(ifs);
			if (root.contains("instances") && root["instances"].is_array()) {
				for (auto const& item : root["instances"]) {
					if (auto rec = InstanceFromJson(item)) {
						if (rec->instance_id != instance_id && IsProcessAlive(rec->pid)) {
							live.push_back(std::move(*rec));
						}
					}
				}
			}
		} catch (...) {
			return;
		}
	}
	WriteInstancesFileAtomic(path, live);
}

// ---------------------------------------------------------------------------
// ServiceGateway Implementation
// ---------------------------------------------------------------------------

struct ServiceGateway::Impl {
	struct ToolEntry {
		McpToolSpec spec;
		ToolHandlerFn handler;
	};
	struct ResourceEntry {
		McpResourceSpec spec;
		ResourceHandlerFn handler;
	};

	mutable std::mutex reg_mutex;
	std::map<std::string, ToolEntry> tools;
	std::map<std::string, ResourceEntry> resources;
	PermissionProviderFn perm_provider;
	BridgeHandlerFn bridge_handler;

	std::atomic<bool> running{false};
	std::atomic<uint16_t> bound_port{0};
	std::filesystem::path state_dir;
	std::string instance_id;
	std::string pipe_name;
	std::string bearer_token;
	bool mcp_enabled = true;
	bool bridge_enabled = true;
	InstanceRecord current_record{};

	std::unique_ptr<httplib::Server> server;
	std::thread http_thread;
	std::thread pipe_thread;

	bool AuthorizeRequest(httplib::Request const& req, httplib::Response &res) const {
		if (bearer_token.empty()) return true;
		auto it = req.headers.find("Authorization");
		if (it != req.headers.end()) {
			std::string_view val = it->second;
			if (val.starts_with("Bearer ") && ConstantTimeEquals(val.substr(7), bearer_token)) {
				return true;
			}
		}
		auto it2 = req.headers.find("X-Hibiki-Token");
		if (it2 != req.headers.end() && ConstantTimeEquals(it2->second, bearer_token)) {
			return true;
		}
		res.status = 401;
		res.set_content(R"({"error":"Unauthorized: valid Bearer token required"})", "application/json");
		return false;
	}

	void ApplyLocalCors(httplib::Request const& req, httplib::Response &res) const {
		auto it = req.headers.find("Origin");
		if (it != req.headers.end()) {
			std::string const& orig = it->second;
			if (orig.starts_with("http://127.0.0.1") || orig.starts_with("http://localhost") ||
			    orig.starts_with("https://127.0.0.1") || orig.starts_with("https://localhost") ||
			    orig == "null") {
				res.set_header("Access-Control-Allow-Origin", orig);
				res.set_header("Access-Control-Allow-Headers", "Authorization, Content-Type, X-Hibiki-Token, Mcp-Session-Id");
				res.set_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
			}
		}
	}

	void PipeServerLoop(ServiceGateway *owner) {
#ifdef _WIN32
		while (running.load(std::memory_order_acquire)) {
			HANDLE pipe = CreateNamedPipeA(
				pipe_name.c_str(),
				PIPE_ACCESS_DUPLEX,
				PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
				PIPE_UNLIMITED_INSTANCES,
				65536,
				65536,
				0,
				nullptr);
			if (pipe == INVALID_HANDLE_VALUE) {
				std::this_thread::sleep_for(std::chrono::milliseconds(100));
				continue;
			}

			BOOL const connected = ConnectNamedPipe(pipe, nullptr) ? TRUE : (GetLastError() == ERROR_PIPE_CONNECTED);
			if (!connected || !running.load(std::memory_order_acquire)) {
				CloseHandle(pipe);
				continue;
			}

			// Handle newline-delimited JSON-RPC frames over this client connection
			std::string pending;
			char buf[4096];
			DWORD bytes_read = 0;
			while (running.load(std::memory_order_acquire) && ReadFile(pipe, buf, sizeof(buf), &bytes_read, nullptr) && bytes_read > 0) {
				pending.append(buf, bytes_read);
				size_t nl = std::string::npos;
				while ((nl = pending.find('\n')) != std::string::npos) {
					std::string line = pending.substr(0, nl);
					pending.erase(0, nl + 1);
					if (!line.empty() && line.back() == '\r') line.pop_back();
					if (line.empty()) continue;

					auto resp = owner->HandleMcpJsonRpc(line);
					if (resp) {
						std::string out = *resp + "\n";
						DWORD written = 0;
						WriteFile(pipe, out.data(), static_cast<DWORD>(out.size()), &written, nullptr);
					}
				}
			}

			FlushFileBuffers(pipe);
			DisconnectNamedPipe(pipe);
			CloseHandle(pipe);
		}
#else
		(void)owner;
#endif
	}
};

ServiceGateway::ServiceGateway() : impl_(std::make_unique<Impl>()) {}

ServiceGateway::~ServiceGateway() {
	Stop();
}

void ServiceGateway::RegisterTool(McpToolSpec spec, ToolHandlerFn handler) {
	std::lock_guard lock(impl_->reg_mutex);
	std::string name = spec.name;
	impl_->tools[name] = Impl::ToolEntry{std::move(spec), std::move(handler)};
}

void ServiceGateway::RegisterResource(McpResourceSpec spec, ResourceHandlerFn handler) {
	std::lock_guard lock(impl_->reg_mutex);
	std::string uri = spec.uri;
	impl_->resources[uri] = Impl::ResourceEntry{std::move(spec), std::move(handler)};
}

void ServiceGateway::SetPermissionProvider(PermissionProviderFn fn) {
	std::lock_guard lock(impl_->reg_mutex);
	impl_->perm_provider = std::move(fn);
}

void ServiceGateway::SetBridgeHandler(BridgeHandlerFn fn) {
	std::lock_guard lock(impl_->reg_mutex);
	impl_->bridge_handler = std::move(fn);
}

std::optional<std::string> ServiceGateway::HandleMcpJsonRpc(std::string_view request_json) const {
	json req;
	try {
		req = json::parse(request_json);
	} catch (std::exception const& e) {
		return MakeRpcError(nullptr, -32700, std::string("Parse error: ") + e.what()).dump();
	}

	if (!req.is_object()) {
		return MakeRpcError(nullptr, -32600, "Invalid Request: expected JSON object").dump();
	}

	bool const has_id = req.contains("id") && !req["id"].is_null();
	json const id = has_id ? req["id"] : json(nullptr);
	std::string const method = req.value("method", std::string{});
	json const params = req.contains("params") && req["params"].is_object() ? req["params"] : json::object();

	// Notifications carry no `id` and expect no JSON-RPC response
	if (method == "notifications/initialized" || method == "notifications/cancelled" || (!has_id && method.starts_with("notifications/"))) {
		return std::nullopt;
	}

	if (method == "initialize") {
		json res = {
			{"jsonrpc", "2.0"},
			{"id", id},
			{"result", {
				{"protocolVersion", "2025-03-26"},
				{"capabilities", {
					{"tools", {{"listChanged", false}}},
					{"resources", {{"subscribe", false}, {"listChanged", false}}},
				}},
				{"serverInfo", {
					{"name", "aegisub-hibiki"},
					{"version", "1.0.0"},
				}}
			}}
		};
		return res.dump();
	}

	if (method == "ping") {
		return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", json::object()}}.dump();
	}

	if (method == "tools/list") {
		json arr = json::array();
		std::lock_guard lock(impl_->reg_mutex);
		for (auto const& [name, entry] : impl_->tools) {
			json schema = json::object({{"type", "object"}, {"properties", json::object()}});
			if (!entry.spec.input_schema_json.empty()) {
				try {
					schema = json::parse(entry.spec.input_schema_json);
				} catch (...) {
				}
			}
			arr.push_back({
				{"name", entry.spec.name},
				{"description", entry.spec.description},
				{"inputSchema", std::move(schema)},
			});
		}
		return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"tools", std::move(arr)}}}}.dump();
	}

	if (method == "tools/call") {
		std::string const tool_name = params.value("name", std::string{});
		json const args = params.contains("arguments") && params["arguments"].is_object()
			? params["arguments"]
			: json::object();

		McpToolSpec spec{};
		ToolHandlerFn handler;
		PermissionProviderFn perm_fn;
		{
			std::lock_guard lock(impl_->reg_mutex);
			auto it = impl_->tools.find(tool_name);
			if (it == impl_->tools.end()) {
				return MakeRpcError(id, -32601, "Unknown tool: " + tool_name).dump();
			}
			spec = it->second.spec;
			handler = it->second.handler;
			perm_fn = impl_->perm_provider;
		}

		ServicePermissions const perms = perm_fn ? perm_fn() : ServicePermissions{};
		if (!perms.Permits(spec.required_tier)) {
			const char *tier_name = (spec.required_tier == PermissionTier::EditSubtitles)
				? "Hibiki/MCP/Allow Edit"
				: "Hibiki/MCP/Allow Files And Commands";
			json tool_err = {
				{"jsonrpc", "2.0"},
				{"id", id},
				{"result", {
					{"isError", true},
					{"content", json::array({
						{{"type", "text"}, {"text", std::string("Permission denied: enable ") + tier_name + " to invoke " + tool_name}}
					})}
				}}
			};
			return tool_err.dump();
		}

		ActionResult ar;
		try {
			ar = handler ? handler(args.dump()) : ActionResult::Fail("Tool handler missing");
		} catch (std::exception const& e) {
			ar = ActionResult::Fail(std::string("Unhandled tool exception: ") + e.what(), 500, -32603);
		}

		json content = json::array();
		if (ar.ok) {
			content.push_back({{"type", "text"}, {"text", ar.payload_json}});
			if (!ar.image_base64.empty()) {
				content.push_back({
					{"type", "image"},
					{"data", ar.image_base64},
					{"mimeType", ar.image_mime},
				});
			}
		} else {
			content.push_back({{"type", "text"}, {"text", ar.error_message}});
		}

		return json{
			{"jsonrpc", "2.0"},
			{"id", id},
			{"result", {
				{"isError", !ar.ok},
				{"content", std::move(content)},
			}}
		}.dump();
	}

	if (method == "resources/list") {
		json arr = json::array();
		std::lock_guard lock(impl_->reg_mutex);
		for (auto const& [uri, entry] : impl_->resources) {
			arr.push_back({
				{"uri", entry.spec.uri},
				{"name", entry.spec.name},
				{"description", entry.spec.description},
				{"mimeType", entry.spec.mime_type},
			});
		}
		return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"resources", std::move(arr)}}}}.dump();
	}

	if (method == "resources/read") {
		std::string const uri = params.value("uri", std::string{});
		McpResourceSpec spec{};
		ResourceHandlerFn handler;
		{
			std::lock_guard lock(impl_->reg_mutex);
			auto it = impl_->resources.find(uri);
			if (it == impl_->resources.end()) {
				return MakeRpcError(id, -32602, "Unknown resource URI: " + uri).dump();
			}
			spec = it->second.spec;
			handler = it->second.handler;
		}
		ActionResult ar;
		try {
			ar = handler ? handler(uri) : ActionResult::Fail("Resource handler missing");
		} catch (std::exception const& e) {
			ar = ActionResult::Fail(e.what());
		}
		if (!ar.ok) {
			return MakeRpcError(id, -32603, ar.error_message).dump();
		}
		return json{
			{"jsonrpc", "2.0"},
			{"id", id},
			{"result", {
				{"contents", json::array({
					{
						{"uri", spec.uri},
						{"mimeType", spec.mime_type},
						{"text", ar.payload_json},
					}
				})}
			}}
		}.dump();
	}

	return MakeRpcError(id, -32601, "Method not found: " + method).dump();
}

bool ServiceGateway::Start(
	std::filesystem::path const& state_dir,
	uint16_t preferred_port,
	std::string bearer_token,
	bool enable_mcp,
	bool enable_bridge)
{
	Stop();

	impl_->state_dir = state_dir;
	impl_->mcp_enabled = enable_mcp;
	impl_->bridge_enabled = enable_bridge;
	impl_->bearer_token = bearer_token.empty() ? LoadOrCreateBearerToken(state_dir) : std::move(bearer_token);
	uint64_t const pid = CurrentPid();
	static std::atomic<uint32_t> s_local_seq{0};
	uint32_t const seq = s_local_seq.fetch_add(1, std::memory_order_relaxed);
	std::string const suffix = (seq == 0) ? std::to_string(pid) : (std::to_string(pid) + "_" + std::to_string(seq));
	impl_->instance_id = "hibiki-" + suffix;
#ifdef _WIN32
	impl_->pipe_name = "\\\\.\\pipe\\AegisubHibiki_" + suffix;
#else
	impl_->pipe_name = (state_dir / ("hibiki_" + suffix + ".sock")).string();
#endif

	impl_->server = std::make_unique<httplib::Server>();
	impl_->server->set_read_timeout(15, 0);
	impl_->server->set_write_timeout(30, 0);
	impl_->server->set_payload_max_length(32 * 1024 * 1024); // 32 MiB for PNGs & large tracks
#ifdef _WIN32
	// On Windows, SO_REUSEADDR allows silent port hijacking between multiple instances!
	// Force SO_EXCLUSIVEADDRUSE so bind_to_port reliably detects occupied ports and falls back.
	impl_->server->set_socket_options([](socket_t sock) {
		int const exclusive = 1;
		setsockopt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char *>(&exclusive), sizeof(exclusive));
	});
#endif

	// CORS preflight for local plugins / CEP panels
	impl_->server->Options(R"(/.*)", [this](httplib::Request const& req, httplib::Response &res) {
		impl_->ApplyLocalCors(req, res);
		res.status = 204;
	});

	// Public lightweight discovery endpoint (exposes zero secrets/subtitle data)
	impl_->server->Get("/health", [this](httplib::Request const& req, httplib::Response &res) {
		impl_->ApplyLocalCors(req, res);
		json j = {
			{"ok", true},
			{"app", "Aegisub-Hibiki"},
			{"instance_id", impl_->instance_id},
			{"mcp_enabled", impl_->mcp_enabled},
			{"bridge_enabled", impl_->bridge_enabled},
		};
		res.set_content(j.dump(), "application/json");
	});

	// MCP Streamable HTTP endpoint (`POST /mcp`)
	if (enable_mcp) {
		impl_->server->Post("/mcp", [this](httplib::Request const& req, httplib::Response &res) {
			impl_->ApplyLocalCors(req, res);
			if (!impl_->AuthorizeRequest(req, res)) return;
			auto out = HandleMcpJsonRpc(req.body);
			if (!out) {
				res.status = 202;
				return;
			}
			res.status = 200;
			res.set_content(*out, "application/json");
		});
	}

	// Hibiki Bridge v1 REST endpoints (`/bridge/v1/*`) for AE / BAE / Mocha / Blender
	if (enable_bridge) {
		auto handle_bridge = [this](httplib::Request const& req, httplib::Response &res) {
			impl_->ApplyLocalCors(req, res);
			if (!impl_->AuthorizeRequest(req, res)) return;
			BridgeHandlerFn fn;
			{
				std::lock_guard lock(impl_->reg_mutex);
				fn = impl_->bridge_handler;
			}
			if (!fn) {
				res.status = 501;
				res.set_content(R"({"error":"Bridge handler not registered"})", "application/json");
				return;
			}
			ActionResult ar;
			try {
				ar = fn(req.method, req.path, req.body);
			} catch (std::exception const& e) {
				ar = ActionResult::Fail(e.what(), 500);
			}
			res.status = ar.http_status;
			if (ar.ok) {
				res.set_content(ar.payload_json, "application/json");
			} else {
				res.set_content(json{{"ok", false}, {"error", ar.error_message}}.dump(), "application/json");
			}
		};
		impl_->server->Get(R"(/bridge/v1/.*)", handle_bridge);
		impl_->server->Post(R"(/bridge/v1/.*)", handle_bridge);
	}

	// Dynamic port binding on loopback 127.0.0.1 only (never expose to 0.0.0.0!)
	// Skip ports already claimed by live sibling instances in instances.json.
	std::vector<uint16_t> claimed_ports;
	for (auto const& rec : ListLiveInstances(state_dir)) {
		if (rec.port > 0) claimed_ports.push_back(rec.port);
	}
	uint16_t bound = 0;
	uint16_t const base_port = preferred_port == 0 ? 42062 : preferred_port;
	for (uint16_t p = base_port; p < base_port + 32; ++p) {
		if (std::find(claimed_ports.begin(), claimed_ports.end(), p) != claimed_ports.end()) continue;
		if (impl_->server->bind_to_port("127.0.0.1", static_cast<int>(p))) {
			bound = p;
			break;
		}
	}
	if (bound == 0) {
		int const ephemeral = impl_->server->bind_to_any_port("127.0.0.1");
		if (ephemeral > 0 && ephemeral <= 65535) {
			bound = static_cast<uint16_t>(ephemeral);
		}
	}
	if (bound == 0) {
		impl_->server.reset();
		return false;
	}

	impl_->bound_port.store(bound, std::memory_order_release);
	impl_->running.store(true, std::memory_order_release);

	impl_->current_record = InstanceRecord{
		.pid = pid,
		.instance_id = impl_->instance_id,
		.pipe_name = impl_->pipe_name,
		.http_url = "http://127.0.0.1:" + std::to_string(bound),
		.port = bound,
		.token_path = (state_dir / "mcp_token.txt").string(),
		.project_file = "",
		.video_file = "",
		.started_unix_ms = UnixNowMs(),
	};
	UpsertInstanceRecord(state_dir, impl_->current_record);

	impl_->http_thread = std::thread([this]() {
		if (impl_->server) impl_->server->listen_after_bind();
	});

#ifdef _WIN32
	if (enable_mcp) {
		impl_->pipe_thread = std::thread([this]() {
			impl_->PipeServerLoop(this);
		});
	}
#endif
	return true;
}

void ServiceGateway::UpdateInstanceMetadata(std::string project_file, std::string video_file) {
	if (!impl_->running.load(std::memory_order_acquire)) return;
	impl_->current_record.project_file = std::move(project_file);
	impl_->current_record.video_file = std::move(video_file);
	UpsertInstanceRecord(impl_->state_dir, impl_->current_record);
}

void ServiceGateway::Stop() {
	bool expected = true;
	if (!impl_->running.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) {
		return;
	}

	if (impl_->server) {
		impl_->server->stop();
	}

#ifdef _WIN32
	// Unblock ConnectNamedPipe cleanly by opening and closing a dummy client handle
	if (!impl_->pipe_name.empty()) {
		HANDLE h = CreateFileA(impl_->pipe_name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
		if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
	}
#endif

	if (impl_->http_thread.joinable()) impl_->http_thread.join();
	if (impl_->pipe_thread.joinable()) impl_->pipe_thread.join();

	impl_->server.reset();
	impl_->bound_port.store(0, std::memory_order_release);
	if (!impl_->state_dir.empty() && !impl_->instance_id.empty()) {
		RemoveInstanceRecord(impl_->state_dir, impl_->instance_id);
	}
}

bool ServiceGateway::IsRunning() const noexcept {
	return impl_->running.load(std::memory_order_acquire);
}

uint16_t ServiceGateway::BoundPort() const noexcept {
	return impl_->bound_port.load(std::memory_order_acquire);
}

std::string ServiceGateway::InstanceId() const { return impl_->instance_id; }
std::string ServiceGateway::PipeName() const { return impl_->pipe_name; }
std::string ServiceGateway::BearerToken() const { return impl_->bearer_token; }
std::string ServiceGateway::HttpBaseUrl() const {
	uint16_t const p = BoundPort();
	return p ? ("http://127.0.0.1:" + std::to_string(p)) : "";
}
size_t ServiceGateway::ToolCount() const noexcept {
	std::lock_guard lock(impl_->reg_mutex);
	return impl_->tools.size();
}

std::string ServiceGateway::BuildMcpClientConfigJson(std::string const& exe_path) const {
	json j = {
		{"mcpServers", {
			{"aegisub-hibiki", {
				{"command", exe_path},
				{"args", json::array({"--mcp-stdio"})}
			}},
			{"aegisub-hibiki-http", {
				{"url", HttpBaseUrl() + "/mcp"},
				{"headers", {
					{"Authorization", "Bearer " + impl_->bearer_token}
				}}
			}}
		}}
	};
	return j.dump(2);
}

std::optional<std::string> ForwardMcpJsonRpcToInstance(
	InstanceRecord const& target,
	std::string const& bearer_token,
	std::string_view request_json)
{
#ifdef _WIN32
	if (!target.pipe_name.empty()) {
		HANDLE h = CreateFileA(
			target.pipe_name.c_str(),
			GENERIC_READ | GENERIC_WRITE,
			0, nullptr, OPEN_EXISTING, 0, nullptr);
		if (h != INVALID_HANDLE_VALUE) {
			std::string payload(request_json);
			payload.push_back('\n');
			DWORD written = 0;
			BOOL const wok = WriteFile(h, payload.data(), static_cast<DWORD>(payload.size()), &written, nullptr);
			std::string reply;
			if (wok) {
				char buf[4096];
				DWORD got = 0;
				while (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got > 0) {
					reply.append(buf, got);
					if (reply.find('\n') != std::string::npos) break;
				}
			}
			CloseHandle(h);
			auto const nl = reply.find('\n');
			if (nl != std::string::npos) reply.resize(nl);
			if (!reply.empty()) return reply;
		}
	}
#endif

	if (target.port > 0) {
		httplib::Client cli("127.0.0.1", static_cast<int>(target.port));
		cli.set_read_timeout(30, 0);
		httplib::Headers hdrs;
		if (!bearer_token.empty()) {
			hdrs.emplace("Authorization", "Bearer " + bearer_token);
		}
		if (auto res = cli.Post("/mcp", hdrs, std::string(request_json), "application/json")) {
			if (res->status == 200 && !res->body.empty()) return res->body;
			if (res->status == 202) return std::nullopt;
		}
	}
	return std::nullopt;
}

int RunMcpStdioLoop(
	std::filesystem::path const& state_dir,
	std::string const& preferred_instance_id,
	ServiceGateway const* local_fallback)
{
#ifdef _WIN32
	_setmode(_fileno(stdin), _O_BINARY);
	_setmode(_fileno(stdout), _O_BINARY);
#endif

	std::string const token = LoadOrCreateBearerToken(state_dir);

	auto pick_target = [&]() -> std::optional<InstanceRecord> {
		auto live = ListLiveInstances(state_dir);
		if (live.empty()) return std::nullopt;
		if (!preferred_instance_id.empty()) {
			for (auto const& r : live) {
				if (r.instance_id == preferred_instance_id) return r;
			}
		}
		// Pick the most recently started active GUI instance
		return *std::max_element(live.begin(), live.end(), [](InstanceRecord const& a, InstanceRecord const& b) {
			return a.started_unix_ms < b.started_unix_ms;
		});
	};

	std::string line;
	while (std::getline(std::cin, line)) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		if (line.empty()) continue;

		std::optional<std::string> response;
		if (auto target = pick_target()) {
			response = ForwardMcpJsonRpcToInstance(*target, token, line);
		} else if (local_fallback) {
			response = local_fallback->HandleMcpJsonRpc(line);
		} else {
			// Still answer initialize / ping cleanly even before GUI launches, and report clear hint on tool calls
			try {
				auto req = json::parse(line);
				std::string const m = req.value("method", std::string{});
				if (m == "initialize" || m == "ping") {
					ServiceGateway stub;
					response = stub.HandleMcpJsonRpc(line);
				} else if (req.contains("id") && !req["id"].is_null()) {
					response = MakeRpcError(req["id"], -32001,
						"No running Aegisub-Hibiki GUI instance found. Launch Aegisub-Hibiki (with MCP enabled) or pass --headless.").dump();
				}
			} catch (...) {
			}
		}

		if (response) {
			std::cout << *response << "\n" << std::flush;
		}
	}
	return 0;
}

} // namespace hibiki
