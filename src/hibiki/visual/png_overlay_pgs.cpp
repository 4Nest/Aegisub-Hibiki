// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "hibiki/png_overlay_pgs.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wincodec.h>
#endif

namespace hibiki {

namespace fs = std::filesystem;

namespace {

std::string PathToUtf8(fs::path const& p) {
	auto u8 = p.u8string();
	return std::string(reinterpret_cast<char const*>(u8.data()), u8.size());
}

std::string ToLowerAscii(std::string_view sv) {
	std::string s(sv);
	for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return s;
}

std::string FmtNum(double v, int prec = 2) {
	if (std::fabs(v) < 1e-6) v = 0.0;
	char buf[64];
	std::snprintf(buf, sizeof(buf), "%.*f", prec, v);
	std::string s(buf);
	if (s.find('.') != std::string::npos) {
		while (!s.empty() && s.back() == '0') s.pop_back();
		if (!s.empty() && s.back() == '.') s.pop_back();
	}
	if (s == "-0") s = "0";
	return s;
}

// Natural filename sort so frame_2.png sorts before frame_10.png
bool NaturalLess(std::string const& a, std::string const& b) {
	size_t i = 0, j = 0;
	while (i < a.size() && j < b.size()) {
		if (std::isdigit(static_cast<unsigned char>(a[i])) && std::isdigit(static_cast<unsigned char>(b[j]))) {
			size_t i0 = i, j0 = j;
			while (i < a.size() && a[i] == '0') ++i;
			while (j < b.size() && b[j] == '0') ++j;
			size_t i1 = i, j1 = j;
			while (i1 < a.size() && std::isdigit(static_cast<unsigned char>(a[i1]))) ++i1;
			while (j1 < b.size() && std::isdigit(static_cast<unsigned char>(b[j1]))) ++j1;
			size_t const len_a = i1 - i;
			size_t const len_b = j1 - j;
			if (len_a != len_b) return len_a < len_b;
			for (size_t k = 0; k < len_a; ++k) {
				if (a[i + k] != b[j + k]) return a[i + k] < b[j + k];
			}
			// Equal numeric value: shorter leading zeros first
			if ((i1 - i0) != (j1 - j0)) return (i1 - i0) < (j1 - j0);
			i = i1;
			j = j1;
		} else {
			int const ca = std::tolower(static_cast<unsigned char>(a[i]));
			int const cb = std::tolower(static_cast<unsigned char>(b[j]));
			if (ca != cb) return ca < cb;
			++i;
			++j;
		}
	}
	return a.size() < b.size();
}

#ifdef _WIN32
std::wstring Utf8ToWide(std::string_view s) {
	if (s.empty()) return {};
	int const n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
	if (n <= 0) return {};
	std::wstring w(static_cast<size_t>(n), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
	return w;
}

struct ComInitGuard {
	bool uninit = false;
	ComInitGuard() {
		HRESULT const hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		if (SUCCEEDED(hr)) uninit = true;
	}
	~ComInitGuard() {
		if (uninit) CoUninitialize();
	}
};
#endif

struct PixelBBox {
	int min_x = 0, min_y = 0, max_x = -1, max_y = -1;
	bool valid() const noexcept { return max_x >= min_x && max_y >= min_y; }
	int width() const noexcept { return valid() ? (max_x - min_x + 1) : 0; }
	int height() const noexcept { return valid() ? (max_y - min_y + 1) : 0; }
};

PixelBBox ComputeAlphaBBox(DecodedBgraImage const& img) {
	PixelBBox bb{img.width, img.height, -1, -1};
	for (int y = 0; y < img.height; ++y) {
		uint8_t const* row = img.bgra.data() + static_cast<size_t>(y) * img.width * 4;
		for (int x = 0; x < img.width; ++x) {
			if (row[x * 4 + 3] > 0) {
				if (x < bb.min_x) bb.min_x = x;
				if (x > bb.max_x) bb.max_x = x;
				if (y < bb.min_y) bb.min_y = y;
				if (y > bb.max_y) bb.max_y = y;
			}
		}
	}
	return bb;
}

uint64_t HashBgraRect(DecodedBgraImage const& img, int rx, int ry, int rw, int rh) {
	uint64_t h = 14695981039346656037ULL;
	auto mix = [&](uint64_t v) { h ^= v; h *= 1099511628211ULL; };
	mix(static_cast<uint64_t>(rx));
	mix(static_cast<uint64_t>(ry));
	mix(static_cast<uint64_t>(rw));
	mix(static_cast<uint64_t>(rh));
	for (int y = 0; y < rh; ++y) {
		uint8_t const* p = img.bgra.data() + (static_cast<size_t>(ry + y) * img.width + rx) * 4;
		size_t const bytes = static_cast<size_t>(rw) * 4;
		for (size_t i = 0; i < bytes; ++i) {
			h ^= p[i];
			h *= 1099511628211ULL;
		}
	}
	return h;
}

std::string FormatVsModImgPath(fs::path const& target_png, std::string const& ass_dir_utf8, bool use_relative) {
	std::string out_path;
	if (use_relative && !ass_dir_utf8.empty()) {
		std::error_code ec;
		fs::path const base = fs::u8path(ass_dir_utf8);
		fs::path const rel = fs::relative(target_png, base, ec);
		if (!ec && !rel.empty() && !rel.is_absolute()) {
			out_path = PathToUtf8(rel);
		}
	}
	if (out_path.empty()) {
		out_path = PathToUtf8(target_png);
	}
	// VSFilterMod parses backslash as ASS escape/separator nicely when using forward slashes or clean Windows paths;
	// forward slashes work cleanly across VSFilterMod r5.3.1, AVS+, VapourSynth, and nesuto-ass2pgs.
	std::replace(out_path.begin(), out_path.end(), '\\', '/');
	return out_path;
}

} // namespace

// ---------------------------------------------------------------------------
// Windows WIC PNG Decode & Lossless Sub-Rect Encode
// ---------------------------------------------------------------------------

bool DecodePngFileToBgra8(std::string const& file_path, DecodedBgraImage &out_img, std::string *out_error) {
	out_img = {};
#ifdef _WIN32
	ComInitGuard com;
	IWICImagingFactory *factory = nullptr;
	HRESULT hr = CoCreateInstance(
		CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
		IID_PPV_ARGS(&factory));
	if (FAILED(hr) || !factory) {
		if (out_error) *out_error = "Failed to initialize WIC imaging factory.";
		return false;
	}

	IWICBitmapDecoder *decoder = nullptr;
	IWICBitmapFrameDecode *frame = nullptr;
	IWICFormatConverter *conv = nullptr;
	auto cleanup = [&]() {
		if (conv) conv->Release();
		if (frame) frame->Release();
		if (decoder) decoder->Release();
		if (factory) factory->Release();
	};

	std::wstring const wpath = Utf8ToWide(file_path);
	hr = factory->CreateDecoderFromFilename(
		wpath.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder);
	if (FAILED(hr) || !decoder) {
		if (out_error) *out_error = "Failed to open PNG file: " + file_path;
		cleanup();
		return false;
	}

	hr = decoder->GetFrame(0, &frame);
	if (FAILED(hr) || !frame) {
		if (out_error) *out_error = "Failed to decode PNG frame 0.";
		cleanup();
		return false;
	}

	UINT w = 0, h = 0;
	frame->GetSize(&w, &h);
	if (w == 0 || h == 0 || w > 16384 || h > 16384) {
		if (out_error) *out_error = "Invalid PNG dimensions.";
		cleanup();
		return false;
	}

	hr = factory->CreateFormatConverter(&conv);
	if (FAILED(hr) || !conv) {
		if (out_error) *out_error = "Failed to create WIC format converter.";
		cleanup();
		return false;
	}

	hr = conv->Initialize(
		frame, GUID_WICPixelFormat32bppBGRA,
		WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
	if (FAILED(hr)) {
		if (out_error) *out_error = "Failed to convert PNG to BGRA32.";
		cleanup();
		return false;
	}

	UINT const stride = w * 4;
	out_img.width = static_cast<int>(w);
	out_img.height = static_cast<int>(h);
	out_img.bgra.resize(static_cast<size_t>(stride) * h);
	hr = conv->CopyPixels(nullptr, stride, static_cast<UINT>(out_img.bgra.size()), out_img.bgra.data());
	cleanup();
	if (FAILED(hr)) {
		out_img = {};
		if (out_error) *out_error = "Failed to copy decoded PNG pixels.";
		return false;
	}
	return true;
#else
	(void)file_path;
	if (out_error) *out_error = "PNG decoding is currently implemented on Windows (WIC).";
	return false;
#endif
}

bool EncodeBgra8RectToPngFile(
	DecodedBgraImage const& img,
	int x,
	int y,
	int w,
	int h,
	std::string const& out_png_path,
	std::string *out_error,
	int pad_px,
	int dst_w,
	int dst_h)
{
	if (!img.ok() || x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > img.width || y + h > img.height || pad_px < 0) {
		if (out_error) *out_error = "Invalid crop rectangle for PNG encode.";
		return false;
	}

	int const inner_w = (dst_w > 0) ? dst_w : w;
	int const inner_h = (dst_h > 0) ? dst_h : h;
	int const out_w = inner_w + pad_px * 2;
	int const out_h = inner_h + pad_px * 2;

#ifdef _WIN32
	ComInitGuard com;
	IWICImagingFactory *factory = nullptr;
	IWICStream *stream = nullptr;
	IWICBitmapEncoder *encoder = nullptr;
	IWICBitmapFrameEncode *frame = nullptr;
	IPropertyBag2 *props = nullptr;
	IWICBitmap *src_bmp = nullptr;
	IWICBitmapScaler *scaler = nullptr;

	auto cleanup = [&]() {
		if (scaler) scaler->Release();
		if (src_bmp) src_bmp->Release();
		if (props) props->Release();
		if (frame) frame->Release();
		if (encoder) encoder->Release();
		if (stream) stream->Release();
		if (factory) factory->Release();
	};

	HRESULT hr = CoCreateInstance(
		CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
		IID_PPV_ARGS(&factory));
	if (FAILED(hr) || !factory) {
		if (out_error) *out_error = "Failed to initialize WIC factory for PNG encoding.";
		return false;
	}

	hr = factory->CreateStream(&stream);
	if (FAILED(hr) || !stream) {
		if (out_error) *out_error = "Failed to create WIC output stream.";
		cleanup();
		return false;
	}

	std::wstring const wpath = Utf8ToWide(out_png_path);
	hr = stream->InitializeFromFilename(wpath.c_str(), GENERIC_WRITE);
	if (FAILED(hr)) {
		if (out_error) *out_error = "Failed to open output PNG for writing: " + out_png_path;
		cleanup();
		return false;
	}

	hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
	if (FAILED(hr) || !encoder) {
		if (out_error) *out_error = "Failed to create WIC PNG encoder.";
		cleanup();
		return false;
	}

	hr = encoder->Initialize(stream, WICBitmapEncoderNoCache);
	if (FAILED(hr)) {
		if (out_error) *out_error = "Failed to initialize WIC PNG encoder.";
		cleanup();
		return false;
	}

	hr = encoder->CreateNewFrame(&frame, &props);
	if (FAILED(hr) || !frame) {
		if (out_error) *out_error = "Failed to create PNG encoder frame.";
		cleanup();
		return false;
	}

	hr = frame->Initialize(props);
	if (FAILED(hr)) {
		if (out_error) *out_error = "Failed to initialize PNG frame.";
		cleanup();
		return false;
	}

	hr = frame->SetSize(static_cast<UINT>(out_w), static_cast<UINT>(out_h));
	if (FAILED(hr)) {
		if (out_error) *out_error = "Failed to set PNG frame size.";
		cleanup();
		return false;
	}

	WICPixelFormatGUID pix_fmt = GUID_WICPixelFormat32bppBGRA;
	hr = frame->SetPixelFormat(&pix_fmt);
	if (FAILED(hr)) {
		if (out_error) *out_error = "Failed to set PNG BGRA32 pixel format.";
		cleanup();
		return false;
	}

	// Zero-filled buffer guarantees fully transparent (0,0,0,0) safety border around cropped content
	UINT const dst_stride = static_cast<UINT>(out_w) * 4;
	std::vector<uint8_t> packed(static_cast<size_t>(dst_stride) * out_h, 0);
	if (inner_w == w && inner_h == h) {
		size_t const copy_bytes = static_cast<size_t>(w) * 4;
		for (int row = 0; row < h; ++row) {
			uint8_t const* src_row = img.bgra.data() + (static_cast<size_t>(y + row) * img.width + x) * 4;
			uint8_t *dst_row = packed.data() + (static_cast<size_t>(row + pad_px) * out_w + pad_px) * 4;
			std::copy(src_row, src_row + copy_bytes, dst_row);
		}
	} else {
		// High-quality WIC cubic scale directly to 1:1 ASS PlayRes pixels so VSFilterMod never needs \1img scaling
		UINT const src_stride = static_cast<UINT>(w) * 4;
		std::vector<uint8_t> cropped_src(static_cast<size_t>(src_stride) * h);
		for (int row = 0; row < h; ++row) {
			uint8_t const* src_row = img.bgra.data() + (static_cast<size_t>(y + row) * img.width + x) * 4;
			std::copy(src_row, src_row + src_stride, cropped_src.data() + static_cast<size_t>(row) * src_stride);
		}
		hr = factory->CreateBitmapFromMemory(
			static_cast<UINT>(w), static_cast<UINT>(h), GUID_WICPixelFormat32bppBGRA,
			src_stride, static_cast<UINT>(cropped_src.size()), cropped_src.data(), &src_bmp);
		if (SUCCEEDED(hr) && src_bmp) hr = factory->CreateBitmapScaler(&scaler);
		if (SUCCEEDED(hr) && scaler) {
			hr = scaler->Initialize(src_bmp, static_cast<UINT>(inner_w), static_cast<UINT>(inner_h),
				WICBitmapInterpolationModeHighQualityCubic);
		}
		UINT const scaled_stride = static_cast<UINT>(inner_w) * 4;
		std::vector<uint8_t> scaled_buf(static_cast<size_t>(scaled_stride) * inner_h);
		if (SUCCEEDED(hr) && scaler) {
			hr = scaler->CopyPixels(nullptr, scaled_stride, static_cast<UINT>(scaled_buf.size()), scaled_buf.data());
		}
		if (FAILED(hr)) {
			if (out_error) *out_error = "Failed to scale cropped PNG pixels via WIC.";
			cleanup();
			return false;
		}
		for (int row = 0; row < inner_h; ++row) {
			uint8_t const* srow = scaled_buf.data() + static_cast<size_t>(row) * scaled_stride;
			uint8_t *drow = packed.data() + (static_cast<size_t>(row + pad_px) * out_w + pad_px) * 4;
			std::copy(srow, srow + scaled_stride, drow);
		}
	}

	hr = frame->WritePixels(static_cast<UINT>(out_h), dst_stride, static_cast<UINT>(packed.size()), packed.data());
	if (FAILED(hr)) {
		if (out_error) *out_error = "Failed to write PNG pixels.";
		cleanup();
		return false;
	}

	hr = frame->Commit();
	if (SUCCEEDED(hr)) hr = encoder->Commit();
	cleanup();
	if (FAILED(hr)) {
		if (out_error) *out_error = "Failed to commit encoded PNG file.";
		return false;
	}
	return true;
#else
	(void)img; (void)x; (void)y; (void)w; (void)h; (void)out_png_path; (void)out_w; (void)out_h;
	if (out_error) *out_error = "PNG encoding is currently implemented on Windows (WIC).";
	return false;
#endif
}

bool CompositeBakedRgbWithAlphaMaskPng(
	std::string const& rgb_png_path,
	std::string const& alpha_png_path,
	std::string const& out_png_path,
	std::string *out_error)
{
	DecodedBgraImage rgb_img{};
	DecodedBgraImage alpha_img{};
	if (!DecodePngFileToBgra8(rgb_png_path, rgb_img, out_error)) return false;
	if (!DecodePngFileToBgra8(alpha_png_path, alpha_img, out_error)) return false;
	if (rgb_img.width != alpha_img.width || rgb_img.height != alpha_img.height) {
		if (out_error) *out_error = "RGB and Alpha render frame dimensions do not match.";
		return false;
	}

	size_t const npix = static_cast<size_t>(rgb_img.width) * static_cast<size_t>(rgb_img.height);
	for (size_t i = 0; i < npix; ++i) {
		size_t const off = i * 4;
		uint8_t const a = alpha_img.bgra[off + 3];
		if (a == 0) {
			rgb_img.bgra[off + 0] = 0;
			rgb_img.bgra[off + 1] = 0;
			rgb_img.bgra[off + 2] = 0;
			rgb_img.bgra[off + 3] = 0;
		} else {
			rgb_img.bgra[off + 3] = a;
		}
	}
	return EncodeBgra8RectToPngFile(rgb_img, 0, 0, rgb_img.width, rgb_img.height, out_png_path, out_error, 0, 0, 0);
}

// ---------------------------------------------------------------------------
// VSFilterMod (\1img) PNG Sequence Importer (Multi-Threaded + 4px Transparent Safety Margin)
// ---------------------------------------------------------------------------

VsModPngImportResult BuildVsModPngAssLines(VsModPngImportOptions const& opts) {
	VsModPngImportResult res{};
	if (opts.input_png_dir.empty()) {
		res.error = "Input PNG directory is empty.";
		return res;
	}

	std::error_code ec;
	fs::path const in_dir = fs::u8path(opts.input_png_dir);
	if (!fs::is_directory(in_dir, ec)) {
		res.error = "PNG directory not found: " + opts.input_png_dir;
		return res;
	}

	std::vector<fs::path> png_files;
	for (auto const& entry : fs::directory_iterator(in_dir, ec)) {
		if (!entry.is_regular_file(ec)) continue;
		if (ToLowerAscii(PathToUtf8(entry.path().extension())) == ".png") {
			png_files.push_back(entry.path());
		}
	}
	if (png_files.empty()) {
		res.error = "No .png files found in directory.";
		return res;
	}

	std::sort(png_files.begin(), png_files.end(), [](fs::path const& a, fs::path const& b) {
		return NaturalLess(PathToUtf8(a.filename()), PathToUtf8(b.filename()));
	});

	size_t const n_frames = png_files.size();
	res.source_frame_count = static_cast<int>(n_frames);

	fs::path out_dir = opts.output_img_dir.empty()
		? (opts.auto_crop ? (in_dir / "vsmod_crop") : in_dir)
		: fs::u8path(opts.output_img_dir);
	if (opts.auto_crop) {
		fs::create_directories(out_dir, ec);
	}
	res.output_dir = PathToUtf8(out_dir);

	// Stage 1: Parallel decode + alpha bbox + FNV-1a content hash across worker threads
	struct FrameAnalysis {
		bool ok = false;
		bool empty = false;
		int img_w = 0, img_h = 0;
		int rx = 0, ry = 0, rw = 0, rh = 0;
		uint64_t hash = 0;
		std::string error;
	};
	std::vector<FrameAnalysis> analyses(n_frames);

	unsigned const hw = std::max(1u, std::thread::hardware_concurrency());
	unsigned const n_workers = static_cast<unsigned>(std::min<size_t>(std::min(hw, 8u), n_frames));
	std::atomic<size_t> next_idx{0};
	std::vector<std::thread> workers;
	workers.reserve(n_workers);
	for (unsigned t = 0; t < n_workers; ++t) {
		workers.emplace_back([&]() {
			while (true) {
				size_t const i = next_idx.fetch_add(1);
				if (i >= n_frames) break;
				DecodedBgraImage img{};
				std::string derr;
				if (!DecodePngFileToBgra8(PathToUtf8(png_files[i]), img, &derr)) {
					analyses[i].error = "Failed to decode frame " + std::to_string(i) + ": " + derr;
					continue;
				}
				analyses[i].ok = true;
				analyses[i].img_w = img.width;
				analyses[i].img_h = img.height;
				PixelBBox const bb = ComputeAlphaBBox(img);
				if (!bb.valid()) {
					analyses[i].empty = true;
					continue;
				}
				analyses[i].rx = opts.auto_crop ? bb.min_x : 0;
				analyses[i].ry = opts.auto_crop ? bb.min_y : 0;
				analyses[i].rw = opts.auto_crop ? bb.width() : img.width;
				analyses[i].rh = opts.auto_crop ? bb.height() : img.height;
				if (opts.merge_duplicates) {
					analyses[i].hash = HashBgraRect(img, analyses[i].rx, analyses[i].ry, analyses[i].rw, analyses[i].rh);
				}
			}
		});
	}
	for (auto &w : workers) w.join();

	for (size_t i = 0; i < n_frames; ++i) {
		if (!analyses[i].ok) {
			res.error = analyses[i].error;
			return res;
		}
		if (res.full_width == 0) {
			res.full_width = analyses[i].img_w;
			res.full_height = analyses[i].img_h;
		}
	}

	// Stage 2: Compute optional locked union bbox (eliminates sub-pixel \pos truncation & resampling phase jitter)
	// and plan grid-snapped PNG writes.
	// Add 4px fully transparent safety border on all sides when cropping so VSFilterMod \1img wrap-around
	// texture sampling never leaks opposite-edge glyph pixels as stray bottom/top white dots under any scaling.
	constexpr int kSafePadPx = 4;
	constexpr double kMaxUnionAreaRatio = 0.65;

	bool use_union_bbox = false;
	PixelBBox union_bb{res.full_width, res.full_height, -1, -1};
	if (opts.auto_crop && opts.lock_union_bbox && res.full_width > 0 && res.full_height > 0) {
		int non_empty_count = 0;
		bool same_dims = true;
		for (size_t i = 0; i < n_frames; ++i) {
			auto const& fa = analyses[i];
			if (fa.empty) continue;
			if (fa.img_w != res.full_width || fa.img_h != res.full_height) {
				same_dims = false;
				break;
			}
			++non_empty_count;
			union_bb.min_x = std::min(union_bb.min_x, fa.rx);
			union_bb.min_y = std::min(union_bb.min_y, fa.ry);
			union_bb.max_x = std::max(union_bb.max_x, fa.rx + fa.rw - 1);
			union_bb.max_y = std::max(union_bb.max_y, fa.ry + fa.rh - 1);
		}
		if (same_dims && non_empty_count > 1 && union_bb.valid()) {
			double const area_ratio =
				(static_cast<double>(union_bb.width()) * static_cast<double>(union_bb.height())) /
				(static_cast<double>(res.full_width) * static_cast<double>(res.full_height));
			if (area_ratio <= kMaxUnionAreaRatio) {
				use_union_bbox = true;
			}
		}
	}

	struct WriteTask {
		size_t src_idx = 0;
		fs::path dst_path;
		int rx = 0, ry = 0, rw = 0, rh = 0;
		int dst_w = 0, dst_h = 0;
	};
	std::vector<WriteTask> write_tasks;

	bool have_prev = false;
	uint64_t prev_hash = 0;
	int prev_rx = 0, prev_ry = 0, prev_rw = 0, prev_rh = 0;

	int const res_x = std::max(1, opts.script_res_x);
	int const res_y = std::max(1, opts.script_res_y);
	int saved_idx = 0;

	for (size_t i = 0; i < n_frames; ++i) {
		auto const& fa = analyses[i];
		if (fa.empty) {
			++res.skipped_empty_frames;
			have_prev = false;
			continue;
		}

		int const cur_vframe = opts.start_video_frame + static_cast<int>(i);
		if (opts.merge_duplicates && have_prev &&
			fa.hash == prev_hash && fa.rx == prev_rx && fa.ry == prev_ry && fa.rw == prev_rw && fa.rh == prev_rh &&
			!res.lines.empty() && res.lines.back().end_video_frame + 1 == cur_vframe)
		{
			res.lines.back().end_video_frame = cur_vframe;
			++res.merged_duplicate_frames;
			continue;
		}

		fs::path target_png = png_files[i];
		int const pad_px = opts.auto_crop ? kSafePadPx : 0;

		// Map PNG full-frame pixel coords to ASS PlayRes coords:
		// 1) Letterboxed 16:9 PNG (e.g. 1920x1080) imported into cropped-aspect ASS (e.g. 1920x873 / 1920x800):
		//    preserve true 1:1 aspect ratio and subtract centered top/left letterbox bar instead of squashing vertically!
		double sx = static_cast<double>(res_x) / static_cast<double>(fa.img_w);
		double sy = static_cast<double>(res_y) / static_cast<double>(fa.img_h);
		int origin_offset_x = 0;
		int origin_offset_y = 0;

		bool const png_is_padded_canvas =
			opts.padded_canvas_w > 0 && opts.padded_canvas_h > 0 &&
			std::abs(fa.img_w - opts.padded_canvas_w) <= 2 &&
			std::abs(fa.img_h - opts.padded_canvas_h) <= 2;
		int const unpadded_w = opts.padded_canvas_w - opts.pad_left - opts.pad_right;
		int const unpadded_h = opts.padded_canvas_h - opts.pad_top - opts.pad_bottom;

		if (png_is_padded_canvas && unpadded_w > 0 && unpadded_h > 0 &&
			std::abs(res_y - unpadded_h) <= 2 && std::abs(res_y - opts.padded_canvas_h) > 2)
		{
			sx = static_cast<double>(res_x) / static_cast<double>(unpadded_w);
			sy = static_cast<double>(res_y) / static_cast<double>(unpadded_h);
			origin_offset_x = opts.pad_left;
			origin_offset_y = opts.pad_top;
		} else if (std::abs(fa.img_w - res_x) <= 2 && fa.img_h > res_y + 4) {
			// Implicit letterbox PNG (e.g. 1920x1080 BAE render) into unpadded 1920x873 script
			sx = 1.0;
			sy = 1.0;
			origin_offset_y = (fa.img_h - res_y) / 2;
		} else if (std::abs(fa.img_h - res_y) <= 2 && fa.img_w > res_x + 4) {
			// Implicit pillarbox PNG into narrower script
			sx = 1.0;
			sy = 1.0;
			origin_offset_x = (fa.img_w - res_x) / 2;
		}

		bool const unit_scale = (std::fabs(sx - 1.0) < 0.005 && std::fabs(sy - 1.0) < 0.005);

		int crop_rx = use_union_bbox ? union_bb.min_x : fa.rx;
		int crop_ry = use_union_bbox ? union_bb.min_y : fa.ry;
		int crop_rw = use_union_bbox ? union_bb.width() : fa.rw;
		int crop_rh = use_union_bbox ? union_bb.height() : fa.rh;

		int scaled_inner_w = crop_rw;
		int scaled_inner_h = crop_rh;
		double pos_x = (crop_rx - origin_offset_x) * (unit_scale ? 1.0 : sx) - pad_px;
		double pos_y = (crop_ry - origin_offset_y) * (unit_scale ? 1.0 : sy) - pad_px;

		if (opts.auto_crop) {
			if (!unit_scale) {
				// Snap crop bounds outward onto the exact integer PlayRes pixel grid!
				// Guarantees integer \pos(X, Y) (zero VSFilterMod \1img 0.5px truncation jump)
				// and constant exact downsample ratio (e.g. 2:1 for 4K->1080p, zero resampling phase wobble).
				int const dst_x0 = static_cast<int>(std::floor((crop_rx - origin_offset_x) * sx + 1e-9));
				int const dst_y0 = static_cast<int>(std::floor((crop_ry - origin_offset_y) * sy + 1e-9));
				int const dst_x1 = static_cast<int>(std::ceil((crop_rx + crop_rw - origin_offset_x) * sx - 1e-9));
				int const dst_y1 = static_cast<int>(std::ceil((crop_ry + crop_rh - origin_offset_y) * sy - 1e-9));

				int const sn_x0 = std::clamp(static_cast<int>(std::lround(dst_x0 / sx)) + origin_offset_x, 0, fa.img_w - 1);
				int const sn_y0 = std::clamp(static_cast<int>(std::lround(dst_y0 / sy)) + origin_offset_y, 0, fa.img_h - 1);
				int const sn_x1 = std::clamp(static_cast<int>(std::lround(dst_x1 / sx)) + origin_offset_x, sn_x0 + 1, fa.img_w);
				int const sn_y1 = std::clamp(static_cast<int>(std::lround(dst_y1 / sy)) + origin_offset_y, sn_y0 + 1, fa.img_h);

				crop_rx = sn_x0;
				crop_ry = sn_y0;
				crop_rw = sn_x1 - sn_x0;
				crop_rh = sn_y1 - sn_y0;
				scaled_inner_w = std::max(1, dst_x1 - dst_x0);
				scaled_inner_h = std::max(1, dst_y1 - dst_y0);
				pos_x = static_cast<double>(dst_x0 - pad_px);
				pos_y = static_cast<double>(dst_y0 - pad_px);
			} else {
				scaled_inner_w = crop_rw;
				scaled_inner_h = crop_rh;
				pos_x = static_cast<double>((crop_rx - origin_offset_x) - pad_px);
				pos_y = static_cast<double>((crop_ry - origin_offset_y) - pad_px);
			}

			std::ostringstream fn;
			fn << "f_" << std::setw(4) << std::setfill('0') << saved_idx << ".png";
			target_png = out_dir / fn.str();
			write_tasks.push_back({i, target_png, crop_rx, crop_ry, crop_rw, crop_rh, scaled_inner_w, scaled_inner_h});
			++saved_idx;
		}

		double const draw_w = opts.auto_crop ? static_cast<double>(scaled_inner_w + pad_px * 2) : (fa.rw * sx);
		double const draw_h = opts.auto_crop ? static_cast<double>(scaled_inner_h + pad_px * 2) : (fa.rh * sy);

		std::string const img_ref = FormatVsModImgPath(target_png, opts.ass_file_dir, opts.use_relative_path);
		bool const need_vsmod_scale = (!opts.auto_crop && !unit_scale);

		std::ostringstream ass;
		ass << "{\\an7\\pos(" << FmtNum(pos_x) << "," << FmtNum(pos_y) << ")\\bord0\\shad0\\1img("
		    << img_ref << ",0,-2";
		if (need_vsmod_scale) {
			ass << ",0," << FmtNum(sx * 100.0, 2) << "," << FmtNum(sy * 100.0, 2);
		}
		ass << ")\\p1}m 0 0 l "
		    << FmtNum(draw_w) << " 0 "
		    << FmtNum(draw_w) << " " << FmtNum(draw_h) << " 0 " << FmtNum(draw_h);

		VsModPngAssLine line{};
		line.start_video_frame = cur_vframe;
		line.end_video_frame = cur_vframe;
		line.layer = 1;
		line.actor = opts.actor_name;
		line.effect.clear();
		line.text = ass.str();
		res.lines.push_back(std::move(line));

		have_prev = true;
		prev_hash = fa.hash;
		prev_rx = fa.rx;
		prev_ry = fa.ry;
		prev_rw = fa.rw;
		prev_rh = fa.rh;
	}

	// Stage 3: Parallel write of cropped PNGs (only unique non-duplicate frames)
	if (!write_tasks.empty()) {
		std::atomic<size_t> w_next{0};
		std::mutex err_mtx;
		std::string write_err;
		unsigned const nw = static_cast<unsigned>(std::min<size_t>(std::min(hw, 8u), write_tasks.size()));
		std::vector<std::thread> writers;
		writers.reserve(nw);
		for (unsigned t = 0; t < nw; ++t) {
			writers.emplace_back([&]() {
				while (true) {
					size_t const k = w_next.fetch_add(1);
					if (k >= write_tasks.size()) break;
					auto const& wt = write_tasks[k];
					DecodedBgraImage img{};
					std::string eerr;
					if (!DecodePngFileToBgra8(PathToUtf8(png_files[wt.src_idx]), img, &eerr) ||
						!EncodeBgra8RectToPngFile(img, wt.rx, wt.ry, wt.rw, wt.rh, PathToUtf8(wt.dst_path), &eerr, kSafePadPx, wt.dst_w, wt.dst_h))
					{
						std::lock_guard lk(err_mtx);
						if (write_err.empty()) write_err = "Failed to write cropped PNG: " + eerr;
					}
				}
			});
		}
		for (auto &w : writers) w.join();
		if (!write_err.empty()) {
			res.error = write_err;
			return res;
		}
	}

	res.generated_line_count = static_cast<int>(res.lines.size());
	if (res.lines.empty()) {
		res.error = "All PNG frames were completely transparent (0 lines generated).";
		return res;
	}
	res.ok = true;
	return res;
}

} // namespace hibiki
