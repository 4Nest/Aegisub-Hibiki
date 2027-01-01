// Copyright (c) 2013, Thomas Goyne <plorkyeran@aegisub.org>
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.
//
// THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
// WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
// MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
// ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
// WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
// ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
// OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
//
// Aegisub Project http://www.aegisub.org/

#pragma once

#include "include/aegisub/video_provider.h"
#include "hibiki/logical_canvas.h"

#include <libaegisub/exception.h>
#include <libaegisub/fs.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <set>
#include <wx/event.h>

class AssDialogue;
class AssFile;
class SubtitlesProvider;
class VideoProvider;
class VideoProviderError;
struct AssDialogueBase;
struct VideoFrame;
namespace agi {
	class BackgroundRunner;
	namespace dispatch { class Queue; }
}

/// An asynchronous video decoding and subtitle rendering wrapper
class AsyncVideoProvider {
	/// Asynchronous work queue
	std::unique_ptr<agi::dispatch::Queue> worker;

	/// Subtitles provider
	std::unique_ptr<SubtitlesProvider> subs_provider;
	/// Video provider
	std::unique_ptr<VideoProvider> source_provider;
	/// Event handler to send FrameReady events to
	wxEvtHandler *parent;

	int frame_number = -1; ///< Last frame number requested
	double time = -1.; ///< Time of the frame to pass to the subtitle renderer

	/// Copy of the subtitles file to avoid having to touch the project context
	std::unique_ptr<AssFile> subs;

	/// If >= 0, the subtitles provider current has just the lines visible on
	/// that frame loaded. If -1, the entire file is loaded. If -2, the
	/// currently loaded file is out of date.
	int single_frame = -1;

	/// Last rendered frame number
	int last_rendered = -1;
	/// Last rendered subtitles on that frame
	std::vector<AssDialogueBase> last_lines;
	/// Check if we actually need to honor a frame request or if no visible
	/// lines have actually changed
	bool NeedUpdate(std::vector<AssDialogueBase const*> const& visible_lines);

	std::pair<std::shared_ptr<VideoFrame>, std::shared_ptr<VideoFrame>> ProcFramePair(int frame, double time, bool raw = false);
	std::shared_ptr<VideoFrame> ProcFrame(int frame, double time, bool raw = false);
	std::shared_ptr<VideoFrame> AcquireBuffer(std::vector<std::shared_ptr<VideoFrame>> &pool);

	/// Produce a frame if req_version is still the current version
	void ProcAsync(uint_fast32_t req_version, bool check_updated);

	/// Monotonic counter used to drop frames when changes arrive faster than
	/// they can be rendered
	std::atomic<uint_fast32_t> version{ 0 };

	std::vector<std::shared_ptr<VideoFrame>> buffers;
	std::vector<std::shared_ptr<VideoFrame>> raw_buffers;

	// Decoupled raw-frame cache: editing subtitles or toggling padding skips video re-decoding.
	int cached_raw_frame_num = -1;
	uint64_t colorspace_gen = 1;
	uint64_t cached_raw_cs_gen = 0;
	std::shared_ptr<VideoFrame> cached_raw_source;
	uint64_t cached_padded_gen = 0;
	std::shared_ptr<VideoFrame> cached_padded_raw;

	// Virtual letterbox/pillarbox state (protected by padding_mutex for UI thread queries)
	mutable std::mutex padding_mutex;
	hibiki::VirtualPaddingSpec padding_spec{};
	uint64_t padding_gen = 1;

	// Returns a monochromatic frame with the current dimensions
	VideoFrame GetBlankFrame(bool white);

public:
	/// @brief Load the passed subtitle file
	/// @param subs File to load
	///
	/// This function blocks until is it is safe for the calling thread to
	/// modify subs
	void LoadSubtitles(const AssFile *subs) throw();

	/// @brief Update a previously loaded subtitle file
	/// @param changed Line that has changed
	///
	/// This function only supports changes to a single existing line, and not
	/// insertions or deletions.
	void UpdateSubtitles(const AssDialogue *changed) throw();

	/// @brief Queue a request for a frame
	/// @brief frame Frame number
	/// @brief time  Exact start time of the frame in seconds
	///
	/// This merely queues up a request and deletes any pending requests; there
	/// is no guarantee that the requested frame will ever actually be produced
	void RequestFrame(int frame, double time) throw();

	/// @brief Synchronously get a frame
	/// @brief frame Frame number
	/// @brief time  Exact start time of the frame in seconds
	/// @brief raw   Get raw frame without subtitles
	std::shared_ptr<VideoFrame> GetFrame(int frame, double time, bool raw = false);

	/// @brief Synchronously get the subtitles with transparent background
	/// @brief time  Exact start time of the frame in seconds
	///
	/// This function is not used for drawing the subtitles on the screen and is not
	/// guaranteed that drawing the resulting image on the current raw frame exactly
	/// results in the current rendered frame with subtitles. This function is for
	/// purposes like copying the current subtitles to the clipboard.
	VideoFrame GetSubtitles(double time);

	/// Ask the video provider to change YCbCr matrices
	void SetColorSpace(agi::ycbcr::Header matrix);

	/// Hot-reload the subtitles renderer (e.g. libass <-> CSRI/VSFilterMod) without reloading video.
	void ReloadSubtitlesProvider(agi::BackgroundRunner *br);

	/// Update virtual letterbox/pillarbox padding without reloading video.
	void SetPaddingSpec(hibiki::VirtualPaddingSpec const& spec);
	hibiki::VirtualPaddingSpec GetPaddingSpec() const;
	hibiki::LogicalCanvasMetrics GetCanvasMetrics() const;

	int GetFrameCount() const             { return source_provider->GetFrameCount(); }
	int GetSourceWidth() const            { return source_provider->GetWidth(); }
	int GetSourceHeight() const           { return source_provider->GetHeight(); }
	double GetSourceDAR() const           { return source_provider->GetDAR(); }
	int GetWidth() const;
	int GetHeight() const;
	double GetDAR() const;
	std::pair<int, int> GetDisplayResolution() const;
	agi::vfr::Framerate GetFPS() const    { return source_provider->GetFPS(); }
	std::vector<int> GetKeyFrames() const { return source_provider->GetKeyFrames(); }
	agi::ycbcr::header_colorspace GetColorSpace() const     { return source_provider->GetColorSpace(); }
	agi::ycbcr::header_colorspace GetRealColorSpace() const { return source_provider->GetRealColorSpace(); }
	bool IsHDRorWCG() const { return source_provider->IsHDRorWCG(); }
	std::string GetWarning() const        { return source_provider->GetWarning(); }
	std::string GetDecoderName() const    { return source_provider->GetDecoderName(); }
	bool ShouldSetVideoProperties() const { return source_provider->ShouldSetVideoProperties(); }
	bool HasAudio() const                 { return source_provider->HasAudio(); }

	/// @brief Constructor
	/// @param video_filename File to open
	/// @param parent Event handler to send FrameReady events to
	AsyncVideoProvider(agi::fs::path const& video_filename, agi::ycbcr::Header colormatrix, wxEvtHandler *parent, agi::BackgroundRunner *br);
	~AsyncVideoProvider();
};

/// Event which signals that a requested frame is ready
struct FrameReadyEvent final : public wxEvent {
	/// Frame which is ready (composited with subtitles, including virtual padding if enabled)
	std::shared_ptr<VideoFrame> frame;
	/// Decoupled raw frame without subtitles (same logical canvas & HDR tone mapping as frame)
	std::shared_ptr<VideoFrame> raw_frame;
	/// Time which was used for subtitle rendering
	double time;
	/// Exact video frame index that was actually rendered
	int frame_number;
	wxEvent *Clone() const override { return new FrameReadyEvent(*this); };
	FrameReadyEvent(std::shared_ptr<VideoFrame> frame, std::shared_ptr<VideoFrame> raw_frame, double time, int frame_number)
	: frame(std::move(frame)), raw_frame(std::move(raw_frame)), time(time), frame_number(frame_number) { }
};

// These exceptions are wxEvents so that they can be passed directly back to
// the parent thread as events
struct VideoProviderErrorEvent final : public wxEvent, public agi::Exception {
	wxEvent *Clone() const override { return new VideoProviderErrorEvent(*this); };
	VideoProviderErrorEvent(VideoProviderError const& err);
};

struct SubtitlesProviderErrorEvent final : public wxEvent, public agi::Exception {
	wxEvent *Clone() const override { return new SubtitlesProviderErrorEvent(*this); };
	SubtitlesProviderErrorEvent(std::string const& msg);
};

wxDECLARE_EVENT(EVT_FRAME_READY, FrameReadyEvent);
wxDECLARE_EVENT(EVT_VIDEO_ERROR, VideoProviderErrorEvent);
wxDECLARE_EVENT(EVT_SUBTITLES_ERROR, SubtitlesProviderErrorEvent);
