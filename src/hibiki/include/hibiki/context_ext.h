// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file context_ext.h
/// @brief Single opaque Pimpl slot attached to agi::Context for zero-conflict extensibility.

#pragma once

#include "hibiki/logical_canvas.h"

#include <cstdint>
#include <functional>
#include <memory>

namespace agi { struct Context; }

namespace hibiki {

class ContextExt {
public:
	explicit ContextExt(agi::Context *owner);
	~ContextExt();

	ContextExt(ContextExt const&) = delete;
	ContextExt& operator=(ContextExt const&) = delete;

	/// Execute all registered shutdown hooks immediately in reverse registration order (idempotent).
	void ShutdownNow() noexcept;

	/// Register a teardown callback invoked before core agi::Context members are destroyed.
	void RegisterShutdownHook(std::function<void()> hook);

	VirtualPaddingSpec const& PaddingSpec() const noexcept;
	void SetPaddingSpec(VirtualPaddingSpec const& spec) noexcept;

	/// Monotonically incremented whenever logical canvas padding changes.
	uint64_t CanvasGeneration() const noexcept;

	agi::Context *Owner() const noexcept;

private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
};

} // namespace hibiki
