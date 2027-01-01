// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/context_ext.h"

#include <atomic>
#include <mutex>
#include <vector>

namespace hibiki {

struct ContextExt::Impl {
	agi::Context *owner = nullptr;
	VirtualPaddingSpec padding_spec{};
	std::atomic<uint64_t> canvas_generation{1};

	std::mutex hooks_mutex;
	std::vector<std::function<void()>> shutdown_hooks;
	bool shut_down = false;
};

ContextExt::ContextExt(agi::Context *owner)
: impl_(std::make_unique<Impl>())
{
	impl_->owner = owner;
}

ContextExt::~ContextExt() {
	ShutdownNow();
}

void ContextExt::ShutdownNow() noexcept {
	std::vector<std::function<void()>> hooks;
	{
		std::lock_guard lock(impl_->hooks_mutex);
		if (impl_->shut_down) return;
		impl_->shut_down = true;
		hooks.swap(impl_->shutdown_hooks);
	}

	for (auto it = hooks.rbegin(); it != hooks.rend(); ++it) {
		try {
			if (*it) (*it)();
		} catch (...) {
			// Never allow teardown hooks to terminate during Context destruction.
		}
	}
}

void ContextExt::RegisterShutdownHook(std::function<void()> hook) {
	if (!hook) return;
	std::lock_guard lock(impl_->hooks_mutex);
	if (impl_->shut_down) {
		try {
			hook();
		} catch (...) {}
		return;
	}
	impl_->shutdown_hooks.push_back(std::move(hook));
}

VirtualPaddingSpec const& ContextExt::PaddingSpec() const noexcept {
	return impl_->padding_spec;
}

void ContextExt::SetPaddingSpec(VirtualPaddingSpec const& spec) noexcept {
	if (impl_->padding_spec == spec) return;
	impl_->padding_spec = spec;
	impl_->canvas_generation.fetch_add(1, std::memory_order_relaxed);
}

uint64_t ContextExt::CanvasGeneration() const noexcept {
	return impl_->canvas_generation.load(std::memory_order_relaxed);
}

agi::Context *ContextExt::Owner() const noexcept {
	return impl_->owner;
}

} // namespace hibiki
