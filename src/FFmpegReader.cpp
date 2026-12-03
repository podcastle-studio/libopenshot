/**
 * @file
 * @brief Source file for FFmpegReader class
 * @author Jonathan Thomas <jonathan@openshot.org>, Fabrice Bellard
 *
 * This file is originally based on the Libavformat API example, and then modified
 * by the libopenshot project.
 *
 * @ref License
 */

// Copyright (c) 2008-2024 OpenShot Studios, LLC, Fabrice Bellard
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <thread>	// for std::this_thread::sleep_for
#include <chrono>	// for std::chrono::milliseconds
#include <algorithm>
#include <limits>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <sstream>
#include <unistd.h>
#include <vector>

#include <QTransform>

#include "FFmpegUtilities.h"
#include "HardwareCodecLock.h"
#include "effects/CropHelpers.h"

#include "FFmpegReader.h"
#include "Exceptions.h"
#include "MemoryTrim.h"
#include "QtUtilities.h"   // aligned_free, for the frame-buffer pool below
#include "gpu/CudaInterop.h"
#include "gpu/GpuDevice.h"
#include "gpu/GpuFrame.h"
#include "gpu/GpuTelemetry.h"
#include "gpu/GpuYuv.h"
#include "Timeline.h"
#include "ZmqLogger.h"

#define ENABLE_VAAPI 0

#if USE_HW_ACCEL
#if ENABLE_VAAPI
#include "libavutil/hwcontext_vaapi.h"

typedef struct VAAPIDecodeContext {
	 VAProfile va_profile;
	 VAEntrypoint va_entrypoint;
	 VAConfigID va_config;
	 VAContextID va_context;

#if FF_API_STRUCT_VAAPI_CONTEXT
	// FF_DISABLE_DEPRECATION_WARNINGS
	int have_old_context;
	struct vaapi_context *old_context;
	AVBufferRef *device_ref;
	// FF_ENABLE_DEPRECATION_WARNINGS
#endif

	 AVHWDeviceContext *device;
	 AVVAAPIDeviceContext *hwctx;

	 AVHWFramesContext *frames;
	 AVVAAPIFramesContext *hwfc;

	 enum AVPixelFormat surface_format;
	 int surface_count;
 } VAAPIDecodeContext;
#endif // ENABLE_VAAPI
#endif // USE_HW_ACCEL

// NVDEC straight into CUDA-Vulkan interop images (W23): needs hardware decode, a GPU Skia and the
// CUDA driver headers. Without any of them the reader downloads NVDEC's frames as it always has.
#if USE_HW_ACCEL && defined(OPENSHOT_HAVE_SKIA_GPU) && defined(OPENSHOT_HAVE_CUDA)
#define OPENSHOT_NVDEC_ON_DEVICE 1
extern "C" {
#include <libavutil/hwcontext_cuda.h>
}
#endif

using namespace openshot;

// Serialises every reader's copy -> draw -> submit -> re-arm step on the device (see
// ConvertOnDevice), and a hardware decoder's destruction against it (see Close).
static std::mutex gConvertSequence;

// Normalize deprecated JPEG-range YUVJ formats before creating swscale contexts.
// swscale expects non-YUVJ formats plus explicit color-range metadata.
static AVPixelFormat NormalizeDeprecatedPixFmt(AVPixelFormat pix_fmt, bool& is_full_range) {
	switch (pix_fmt) {
		case AV_PIX_FMT_YUVJ420P:
			is_full_range = true;
			return AV_PIX_FMT_YUV420P;
		case AV_PIX_FMT_YUVJ422P:
			is_full_range = true;
			return AV_PIX_FMT_YUV422P;
		case AV_PIX_FMT_YUVJ444P:
			is_full_range = true;
			return AV_PIX_FMT_YUV444P;
		case AV_PIX_FMT_YUVJ440P:
			is_full_range = true;
			return AV_PIX_FMT_YUV440P;
#ifdef AV_PIX_FMT_YUVJ411P
		case AV_PIX_FMT_YUVJ411P:
			is_full_range = true;
			return AV_PIX_FMT_YUV411P;
#endif
		default:
			return pix_fmt;
	}
}

FFmpegReader::FFmpegReader(const std::string &path, bool inspect_reader)
		: FFmpegReader(path, DurationStrategy::VideoPreferred, inspect_reader) {}

FFmpegReader::FFmpegReader(const std::string &path, DurationStrategy duration_strategy, bool inspect_reader)
		: path(path), pFormatCtx(NULL), videoStream(-1), audioStream(-1), pCodecCtx(NULL), aCodecCtx(NULL),
		  pStream(NULL), aStream(NULL), packet(NULL), pFrame(NULL), is_open(false), is_duration_known(false),
		  check_interlace(false), check_fps(false), duration_strategy(duration_strategy), previous_packet_location{-1, 0},
		  is_seeking(false), seeking_pts(0), seeking_frame(0), is_video_seek(true), seek_count(0),
		  seek_audio_frame_found(0), seek_video_frame_found(0), last_seek_max_frame(-1), seek_stagnant_count(0),
		  last_frame(0), largest_frame_processed(0), current_video_frame(0), audio_pts(0), video_pts(0),
		  hold_packet(false), pts_offset_seconds(0.0), audio_pts_seconds(0.0), video_pts_seconds(0.0),
		  NO_PTS_OFFSET(-99999), source_width(0), source_height(0), source_rotation(0.0), enable_seek(true) {

	// Initialize FFMpeg, and register all formats and codecs
	AV_REGISTER_ALL
	AVCODEC_REGISTER_ALL

	// Init timestamp offsets
	pts_offset_seconds = NO_PTS_OFFSET;
	video_pts_seconds = NO_PTS_OFFSET;
	audio_pts_seconds = NO_PTS_OFFSET;

	// Init cache
	// DISABLE_CACHING is on by default in this fork: an export reads each frame once, so the
	// reader caches cost memory without buying anything. Upstream's floor applies otherwise.
	const bool no_cache = Settings::Instance()->DISABLE_CACHING;
	const int init_working_cache_frames = no_cache ? 1
		: std::max(Settings::Instance()->CACHE_MIN_FRAMES, int(OPEN_MP_NUM_PROCESSORS * info.fps.ToDouble() * 2));
	const int init_final_cache_frames = no_cache ? 1
		: std::max(Settings::Instance()->CACHE_MIN_FRAMES, OPEN_MP_NUM_PROCESSORS * 2);
	working_cache.SetMaxBytesFromInfo(init_working_cache_frames, info.width, info.height, info.sample_rate, info.channels);
	final_cache.SetMaxBytesFromInfo(init_final_cache_frames, info.width, info.height, info.sample_rate, info.channels);

	// Open and Close the reader, to populate its attributes (such as height, width, etc...)
	if (inspect_reader) {
		Open();
		Close();
	}
}

FFmpegReader::~FFmpegReader() {
	if (is_open) {
		// Auto close reader if not already done.
		//
		// Close() drains the decoder, which runs ProcessVideoPacket, which can throw -- and an
		// exception leaving a destructor is terminate(), so a reader that failed to decode used to
		// abort the whole process instead of failing its job. Swallow it here; an explicit Close()
		// still reports.
		try {
			Close();
		} catch (const std::exception& e) {
			ZmqLogger::Instance()->AppendDebugMethod(
				"FFmpegReader::~FFmpegReader (Close threw, swallowed so the destructor cannot "
				"terminate) " + path + ": " + e.what());
		} catch (...) {
			ZmqLogger::Instance()->AppendDebugMethod(
				"FFmpegReader::~FFmpegReader (Close threw, swallowed so the destructor cannot "
				"terminate) " + path);
		}
	}
}

// This struct holds the associated video frame and starting sample # for an audio packet.
bool AudioLocation::is_near(AudioLocation location, int samples_per_frame, int64_t amount) {
	// Is frame even close to this one?
	if (abs(location.frame - frame) >= 2)
		// This is too far away to be considered
		return false;

	// Note that samples_per_frame can vary slightly frame to frame when the
	// audio sampling rate is not an integer multiple of the video fps.
	int64_t diff = samples_per_frame * (location.frame - frame) + location.sample_start - sample_start;
	if (abs(diff) <= amount)
		// close
		return true;

	// not close
	return false;
}

#if USE_HW_ACCEL

namespace {

/// Recycles the RGBA buffers the reader hands to each decoded Frame.
///
/// Every decoded frame needs its own width*height*4 buffer, and at 4K that is 33 MB — above
/// glibc's mmap threshold (which caps at 32 MB), so each frame mmap'd 33 MB and munmap'd it again
/// when its Frame died. The kernel then had to fault and zero every page of it, and because the
/// first thing to touch the buffer is sws_scale, that cost landed *inside* the conversion: 6.5 ms
/// per 4K frame against ffmpeg's 2.7 ms for the identical unscaled yuv420p→rgba converter, and
/// 612k minor faults over 150 frames against ffmpeg's 271k. Reusing the buffers is what closes
/// that gap; there is nothing wrong with the conversion itself.
///
/// Buffers come back through Release(), which is the QImageCleanupFunction on the QImage that
/// wraps them — so a buffer returns when its Frame is destroyed, wherever and whenever that
/// happens. The pool is therefore process-wide, locked, and deliberately never destroyed: a
/// QImage can outlive any static destructor that would take the pool with it.
///
/// Stale contents are not a problem as long as sws_scale writes every pixel of the destination,
/// which is the same reason the memset W08 removed was not needed. It does so only into a stride
/// a whole number of 8-pixel blocks wide: see ProcessVideoPacket, step 5b.
class FrameBufferPool
{
public:
	static FrameBufferPool& Instance() {
		static FrameBufferPool* pool = new FrameBufferPool();   // leaked on purpose, see above
		return *pool;
	}

	/// A 32-byte-aligned buffer of at least @a bytes, recycled when one of that exact size is
	/// free. Null on allocation failure.
	unsigned char* acquire(std::size_t bytes) {
		if (bytes == 0)
			return nullptr;
		{
			const std::lock_guard<std::mutex> lock(mutex);
			for (auto it = free_blocks.begin(); it != free_blocks.end(); ++it) {
				if (it->second != bytes)
					continue;
				unsigned char* address = it->first;
				free_bytes -= bytes;
				free_blocks.erase(it);
				return address;
			}
		}
		unsigned char* address = static_cast<unsigned char*>(aligned_malloc(bytes, 32));
		if (!address)
			return nullptr;
		const std::lock_guard<std::mutex> lock(mutex);
		sizes[address] = bytes;
		return address;
	}

	/// QImageCleanupFunction: hand a buffer back rather than freeing it.
	static void Release(void* address) {
		if (address)
			Instance().put(static_cast<unsigned char*>(address));
	}

private:
	/// How much free memory the pool may sit on. A 4K RGBA frame is 33 MB, so this is about
	/// eight of them — enough to keep several readers and a couple of sizes in flight without
	/// the pool becoming a memory leak in disguise. Peak RSS is a first-class constraint here.
	static constexpr std::size_t kMaxFreeBytes = 256u * 1024u * 1024u;

	void put(unsigned char* address) {
		const std::lock_guard<std::mutex> lock(mutex);
		const auto known = sizes.find(address);
		if (known == sizes.end()) {
			// Not ours — should not happen, but freeing is the safe answer.
			openshot::aligned_free(address);
			return;
		}
		const std::size_t bytes = known->second;
		if (free_bytes + bytes > kMaxFreeBytes) {
			sizes.erase(known);
			openshot::aligned_free(address);
			return;
		}
		free_blocks.emplace_back(address, bytes);
		free_bytes += bytes;
	}

	std::mutex mutex;
	std::vector<std::pair<unsigned char*, std::size_t>> free_blocks;
	std::map<unsigned char*, std::size_t> sizes;   // every buffer the pool still owns
	std::size_t free_bytes = 0;
};

}   // namespace

// Get hardware pix format
static enum AVPixelFormat get_hw_dec_format(AVCodecContext *ctx, const enum AVPixelFormat *pix_fmts)
{
	const enum AVPixelFormat *p;

	// Prefer only the format matching the selected hardware decoder
	int selected = openshot::Settings::Instance()->HARDWARE_DECODER;

	for (p = pix_fmts; *p != AV_PIX_FMT_NONE; p++) {
		switch (*p) {
#if defined(__linux__)
			// Linux pix formats
			case AV_PIX_FMT_VAAPI:
				if (selected == 1) {
					return *p;
				}
				break;
			case AV_PIX_FMT_VDPAU:
				if (selected == 6) {
					return *p;
				}
				break;
#endif
#if defined(_WIN32)
			// Windows pix formats
			case AV_PIX_FMT_DXVA2_VLD:
				if (selected == 3) {
					return *p;
				}
				break;
			case AV_PIX_FMT_D3D11:
				if (selected == 4) {
					return *p;
				}
				break;
#endif
#if defined(__APPLE__)
			// Apple pix formats
			case AV_PIX_FMT_VIDEOTOOLBOX:
				if (selected == 5) {
					return *p;
				}
				break;
#endif
				// Cross-platform pix formats
			case AV_PIX_FMT_CUDA:
				if (selected == 2) {
					return *p;
				}
				break;
			case AV_PIX_FMT_QSV:
				if (selected == 7) {
					return *p;
				}
				break;
			default:
				// This is only here to silence unused-enum warnings
				break;
		}
	}
	ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::get_hw_dec_format (Unable to decode this file using hardware decode)");
	return AV_PIX_FMT_NONE;
}

int FFmpegReader::IsHardwareDecodeSupported(int codecid)
{
	int ret;
	switch (codecid) {
		case AV_CODEC_ID_H264:
		case AV_CODEC_ID_MPEG2VIDEO:
		case AV_CODEC_ID_VC1:
		case AV_CODEC_ID_WMV1:
		case AV_CODEC_ID_WMV2:
		case AV_CODEC_ID_WMV3:
		// The webm codecs and HEVC (2026-09-24): NVDEC decodes all four on every GPU the service
		// targets, and FFmpeg's native decoders expose the CUDA hwaccel for them. A stream the
		// card refuses (an AV1 profile it lacks, 4:4:4) fails before its first frame and
		// ReopenWithoutHardwareDecode() takes it to software, as for H.264.
		case AV_CODEC_ID_HEVC:
		case AV_CODEC_ID_VP8:
		case AV_CODEC_ID_VP9:
		case AV_CODEC_ID_AV1:
			ret = 1;
			break;
		default :
			ret = 0;
			break;
	}
	return ret;
}
#endif // USE_HW_ACCEL

void FFmpegReader::Open() {
	if (is_open)
		return;
	// Prevent async calls to the following code
	const std::lock_guard<std::recursive_mutex> lock(getFrameMutex);
	try {
		OpenStreams();
	} catch (...) {
		// A throw half way used to leave is_open false with everything opened so far still
		// allocated -- format context, codec contexts, the hardware device and this decoder's
		// CUDA stream -- and neither Close() nor the destructor would free it (review L2,
		// 2026-10-01). Past "is_open = true" (the Seek) Close() owns the cleanup.
		if (is_open) {
			try {
				Close();
			} catch (...) {
			}
		} else {
			ReleaseFailedOpen();
		}
		throw;
	}
}

// Free whatever a failed OpenStreams() allocated before it marked the reader open.
void FFmpegReader::ReleaseFailedOpen() {
	{
		const std::lock_guard<std::mutex> codec_lock(HardwareCodecMutex());
		if (pCodecCtx)
			AV_FREE_CONTEXT(pCodecCtx);
		pCodecCtx = nullptr;
		if (aCodecCtx)
			AV_FREE_CONTEXT(aCodecCtx);
		aCodecCtx = nullptr;
#if USE_HW_ACCEL
		if (hw_device_ctx)
			av_buffer_unref(&hw_device_ctx);
		hw_device_ctx = nullptr;
		hw_frames_on_device = false;
		device_luma.reset();
		device_chroma.reset();
#if OPENSHOT_NVDEC_ON_DEVICE
		if (decode_stream) {
			openshot::CudaInterop::Instance().destroyStream(decode_stream);
			decode_stream = nullptr;
		}
#endif
#endif // USE_HW_ACCEL
	}
	if (pFormatCtx)
		avformat_close_input(&pFormatCtx);
	pFormatCtx = nullptr;
}

bool FFmpegReader::RewindFreshOpen() {
	if (!is_open || !pFormatCtx)
		return false;
	if (packet) {
		RemoveAVPacket(packet);
		packet = nullptr;
	}
	avformat_close_input(&pFormatCtx);
	pFormatCtx = nullptr;
	if (avformat_open_input(&pFormatCtx, path.c_str(), NULL, NULL) != 0 ||
		avformat_find_stream_info(pFormatCtx, NULL) < 0 ||
		(videoStream >= 0 && videoStream >= (int) pFormatCtx->nb_streams) ||
		(audioStream >= 0 && audioStream >= (int) pFormatCtx->nb_streams)) {
		// Leave a state Close() can free: it closes a null format context fine.
		if (pFormatCtx)
			avformat_close_input(&pFormatCtx);
		pFormatCtx = nullptr;
		return false;
	}
	if (videoStream >= 0)
		pStream = pFormatCtx->streams[videoStream];
	if (audioStream >= 0)
		aStream = pFormatCtx->streams[audioStream];
	// Nothing was decoded, but packets the scans sent are dropped all the same.
	if (pCodecCtx && avcodec_is_open(pCodecCtx))
		avcodec_flush_buffers(pCodecCtx);
	if (aCodecCtx && avcodec_is_open(aCodecCtx))
		avcodec_flush_buffers(aCodecCtx);
	return true;
}

void FFmpegReader::OpenStreams() {
	// Open reader if not already open
	if (!is_open) {

		// Initialize format context
		pFormatCtx = NULL;
		{
			// force_sw_decode: a reopen after the hardware decoder refused this stream must not
			// pick the hardware decoder again (it did: hw_de_supported is recomputed below).
			hw_de_on = (!force_sw_decode && openshot::Settings::Instance()->HARDWARE_DECODER != 0 ? 1 : 0);
			hw_decode_failed = false;
			hw_decode_error_count = 0;
			ZmqLogger::Instance()->AppendDebugMethod("Decode hardware acceleration settings", "hw_de_on", hw_de_on, "HARDWARE_DECODER", openshot::Settings::Instance()->HARDWARE_DECODER);
		}

		// Open video file (retry up to 3 times with short backoff for transient FS issues)
		int open_ret = 0;
		for (int attempt = 0; attempt < 3; ++attempt) {
			open_ret = avformat_open_input(&pFormatCtx, path.c_str(), NULL, NULL);
			if (open_ret == 0)
				break; // success

			// Clean up before retry
			if (pFormatCtx) {
				avformat_close_input(&pFormatCtx);
				pFormatCtx = NULL;
			}

			// Backoff between attempts (~100ms then ~300ms)
			if (attempt < 2) {
				std::this_thread::sleep_for(std::chrono::milliseconds(attempt == 0 ? 100 : 300));
			}
		}
		if (open_ret != 0)
			throw InvalidFile("File could not be opened.", path);

		// Retrieve stream information
		if (avformat_find_stream_info(pFormatCtx, NULL) < 0)
			throw NoStreamsFound("No streams found in file.", path);

		videoStream = -1;
		audioStream = -1;

		// Init end-of-file detection variables
		packet_status.reset(true);

		// Loop through each stream, and identify the video and audio stream index
		for (unsigned int i = 0; i < pFormatCtx->nb_streams; i++) {
			// Is this a video stream?
			if (AV_GET_CODEC_TYPE(pFormatCtx->streams[i]) == AVMEDIA_TYPE_VIDEO && videoStream < 0) {
				videoStream = i;
				packet_status.video_eof = false;
				packet_status.packets_eof = false;
				packet_status.end_of_file = false;
			}
			// Is this an audio stream?
			if (AV_GET_CODEC_TYPE(pFormatCtx->streams[i]) == AVMEDIA_TYPE_AUDIO && audioStream < 0) {
				audioStream = i;
				packet_status.audio_eof = false;
				packet_status.packets_eof = false;
				packet_status.end_of_file = false;
			}
		}

		if (audioStream == -1) {
			info.has_audio = false;

			// mark audio branch as already finished
			packet_status.audio_eof   = true;
			packet_status.end_of_file = false;   // video not done yet
		}

		if (videoStream == -1 && audioStream == -1)
			throw NoStreamsFound("No video or audio streams found in this file.", path);

		// Is there a video stream?
		if (videoStream != -1) {
			// Set the stream index
			info.video_stream_index = videoStream;

			// Set the codec and codec context pointers
			pStream = pFormatCtx->streams[videoStream];

			// Find the codec ID from stream
			const AVCodecID codecId = AV_FIND_DECODER_CODEC_ID(pStream);

			// Get codec and codec context from stream
			const AVCodec *pCodec = avcodec_find_decoder(codecId);

#if USE_HW_ACCEL
			// FFmpeg prefers libdav1d for AV1, which has no hwaccel; the native decoder has one and
			// nothing else -- it cannot decode in software. So it is chosen only when hardware
			// decode is on, and a stream NVDEC refuses reopens without it (force_sw_decode, set by
			// ReopenWithoutHardwareDecode), back on libdav1d.
			if (codecId == AV_CODEC_ID_AV1 && hw_de_on && !force_sw_decode) {
				if (const AVCodec *native = avcodec_find_decoder_by_name("av1"))
					pCodec = native;
			}
#endif
			// A WebM with alpha (VP8 or VP9) carries the alpha plane as a second stream in
			// Matroska's BlockAdditional, flagged by the track tag alpha_mode=1. Only libvpx
			// decodes it: FFmpeg's native vp8/vp9 decoders and NVDEC drop it and the clip renders
			// opaque (info.has_alpha still says true). av_dict_get matches the key case-
			// insensitively, so a remuxed file's ALPHA_MODE is found too. The choice does not
			// depend on hardware decode, so a reopen with force_sw_decode keeps libvpx.
			if (codecId == AV_CODEC_ID_VP8 || codecId == AV_CODEC_ID_VP9) {
				AVDictionaryEntry *alpha =
					av_dict_get(pFormatCtx->streams[videoStream]->metadata, "alpha_mode", NULL, 0);
				if (alpha && strcmp(alpha->value, "1") == 0) {
					const AVCodec *pref = avcodec_find_decoder_by_name(
						codecId == AV_CODEC_ID_VP8 ? "libvpx" : "libvpx-vp9");
					if (pref) pCodec = pref;               // override native decoder
				}
			}

			AVDictionary *opts = NULL;
			struct DictGuard { AVDictionary **d; ~DictGuard() { av_dict_free(d); } } opts_guard{&opts};
			int retry_decode_open = 2;
			// One codec opens at a time, process-wide (HardwareCodecLock.h): concurrent NVDEC
			// opens and closes from several exports corrupted the driver's state.
			const std::lock_guard<std::mutex> codec_lock(HardwareCodecMutex());
			// If hw accel is selected but hardware cannot handle repeat with software decoding
			do {
				pCodecCtx = AV_GET_CODEC_CONTEXT(pStream, pCodec);
#if USE_HW_ACCEL
				if (hw_de_on && (retry_decode_open==2)) {
					// Up to here no decision is made if hardware or software decode
					hw_de_supported = IsHardwareDecodeSupported(pCodecCtx->codec_id);
					// A VP8 or VP9 with alpha is decoded by libvpx (above; "libvpx" and
					// "libvpx-vp9" both match): NVDEC has no alpha plane and libvpx no hwaccel,
					// so that stream stays in software.
					if (hw_de_supported && pCodec && std::strncmp(pCodec->name, "libvpx", 6) == 0)
						hw_de_supported = 0;
				}
#endif
				retry_decode_open = 0;

				// Set number of threads equal to number of processors (not to exceed 16)
				pCodecCtx->thread_count = std::min(FF_VIDEO_NUM_PROCESSORS, 16);
				// A hardware decoder does the work on the device; FFmpeg's frame threads would only
				// parse the bitstream and each one carries a copy of the codec context, a frame of
				// latency and, with NVDEC, a hwaccel context that four exports times twelve clips
				// times sixteen threads made 768 of on one CUDA context. One run in eight of that
				// crashed inside libnvcuvid's own thread at a decoder's teardown (2026-10-01),
				// invisible to AddressSanitizer. One thread per hardware decoder.
				if (hw_de_on && hw_de_supported) {
					pCodecCtx->thread_count = 1;
					pCodecCtx->thread_type &= ~FF_THREAD_FRAME;
				}

				if (pCodec == NULL) {
					throw InvalidCodec("A valid video codec could not be found for this file.", path);
				}

				// Init options
				av_dict_set(&opts, "strict", "experimental", 0);
#if USE_HW_ACCEL
				if (hw_de_on && hw_de_supported) {
					// Open Hardware Acceleration
					int i_decoder_hw = 0;
					char adapter[256];
					char *adapter_ptr = NULL;
					int adapter_num;
					adapter_num = openshot::Settings::Instance()->HW_DE_DEVICE_SET;
					ZmqLogger::Instance()->AppendDebugMethod(
						"FFmpegReader::Open (hardware decoding device)", "adapter_num", adapter_num);

					// Set hardware pix format (callback)
					pCodecCtx->get_format = get_hw_dec_format;

					if (adapter_num < 3 && adapter_num >=0) {
#if defined(__linux__)
						snprintf(adapter,sizeof(adapter),"/dev/dri/renderD%d", adapter_num+128);
						adapter_ptr = adapter;
						i_decoder_hw = openshot::Settings::Instance()->HARDWARE_DECODER;
						switch (i_decoder_hw) {
								case 1:
									hw_de_av_device_type = AV_HWDEVICE_TYPE_VAAPI;
									break;
								case 2:
									hw_de_av_device_type = AV_HWDEVICE_TYPE_CUDA;
									break;
								case 6:
									hw_de_av_device_type = AV_HWDEVICE_TYPE_VDPAU;
									break;
								case 7:
									hw_de_av_device_type = AV_HWDEVICE_TYPE_QSV;
									break;
								default:
									hw_de_av_device_type = AV_HWDEVICE_TYPE_VAAPI;
									break;
							}

#elif defined(_WIN32)
						adapter_ptr = NULL;
						i_decoder_hw = openshot::Settings::Instance()->HARDWARE_DECODER;
						switch (i_decoder_hw) {
							case 2:
								hw_de_av_device_type = AV_HWDEVICE_TYPE_CUDA;
								break;
							case 3:
								hw_de_av_device_type = AV_HWDEVICE_TYPE_DXVA2;
								break;
							case 4:
								hw_de_av_device_type = AV_HWDEVICE_TYPE_D3D11VA;
								break;
							case 7:
								hw_de_av_device_type = AV_HWDEVICE_TYPE_QSV;
								break;
							default:
								hw_de_av_device_type = AV_HWDEVICE_TYPE_DXVA2;
								break;
						}
#elif defined(__APPLE__)
						adapter_ptr = NULL;
						i_decoder_hw = openshot::Settings::Instance()->HARDWARE_DECODER;
						switch (i_decoder_hw) {
							case 5:
								hw_de_av_device_type =  AV_HWDEVICE_TYPE_VIDEOTOOLBOX;
								break;
							case 7:
								hw_de_av_device_type = AV_HWDEVICE_TYPE_QSV;
								break;
							default:
								hw_de_av_device_type = AV_HWDEVICE_TYPE_VIDEOTOOLBOX;
								break;
						}
#endif

					} else {
						adapter_ptr = NULL; // Just to be sure
					}

					// Check if it is there and writable
#if defined(__linux__)
					if( adapter_ptr != NULL && access( adapter_ptr, W_OK ) == 0 ) {
#elif defined(_WIN32)
					if( adapter_ptr != NULL ) {
#elif defined(__APPLE__)
					if( adapter_ptr != NULL ) {
#endif
						ZmqLogger::Instance()->AppendDebugMethod("Decode Device present using device");
					}
					else {
						adapter_ptr = NULL;  // use default
						ZmqLogger::Instance()->AppendDebugMethod("Decode Device not present using default");
					}

					hw_device_ctx = NULL;
					hw_frames_on_device = false;
#if OPENSHOT_NVDEC_ON_DEVICE
					// NVDEC in the CUDA context that shares memory with the Vulkan device, so its
					// frames can be copied into images Skia samples and never visit host memory.
					// Only with GPU_DECODE on: that is the switch for converting on the GPU at all.
					// Anything short of this is the ordinary device below and the download path.
					if (hw_de_av_device_type == AV_HWDEVICE_TYPE_CUDA &&
						openshot::Settings::Instance()->GPU_DECODE &&
						openshot::CudaInterop::Instance().available()) {
						AVBufferRef *device = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_CUDA);
						if (device) {
							auto *cuda = static_cast<AVCUDADeviceContext *>(
								reinterpret_cast<AVHWDeviceContext *>(device->data)->hwctx);
							openshot::CudaInterop &interop = openshot::CudaInterop::Instance();
							cuda->cuda_ctx = static_cast<CUcontext>(interop.cudaContext());
							// A stream of this decoder's own: NVDEC's output copy and copyNV12 queue
							// in order on it with nothing to synchronise between them, and no other
							// decoder's work shares it (see CudaInterop::createStream for the crash
							// the shared stream caused). The interop's stream is the fallback.
							if (!decode_stream)
								decode_stream = interop.createStream();
							cuda->stream = static_cast<CUstream>(decode_stream ? decode_stream : interop.cudaStream());
							if (av_hwdevice_ctx_init(device) >= 0) {
								hw_device_ctx = device;
								hw_frames_on_device = true;
							} else {
								av_buffer_unref(&device);
							}
						}
					}
#endif
					// Here the first hardware initialisations are made
					if (hw_device_ctx ||
						av_hwdevice_ctx_create(&hw_device_ctx, hw_de_av_device_type, adapter_ptr, NULL, 0) >= 0) {
						if (!(pCodecCtx->hw_device_ctx = av_buffer_ref(hw_device_ctx))) {
							throw InvalidCodec("Hardware device reference create failed.", path);
						}

						/*
						av_buffer_unref(&ist->hw_frames_ctx);
						ist->hw_frames_ctx = av_hwframe_ctx_alloc(hw_device_ctx);
						if (!ist->hw_frames_ctx) {
							av_log(avctx, AV_LOG_ERROR, "Error creating a CUDA frames context\n");
							return AVERROR(ENOMEM);
						}

						frames_ctx = (AVHWFramesContext*)ist->hw_frames_ctx->data;

						frames_ctx->format = AV_PIX_FMT_CUDA;
						frames_ctx->sw_format = avctx->sw_pix_fmt;
						frames_ctx->width = avctx->width;
						frames_ctx->height = avctx->height;

						av_log(avctx, AV_LOG_DEBUG, "Initializing CUDA frames context: sw_format = %s, width = %d, height = %d\n",
								av_get_pix_fmt_name(frames_ctx->sw_format), frames_ctx->width, frames_ctx->height);


						ret = av_hwframe_ctx_init(pCodecCtx->hw_device_ctx);
						ret = av_hwframe_ctx_init(ist->hw_frames_ctx);
						if (ret < 0) {
						  av_log(avctx, AV_LOG_ERROR, "Error initializing a CUDA frame pool\n");
						  return ret;
						}
						*/
					}
					else {
						// No device (CUDA gone after an Xid, a driver without NVDEC): decode in
						// software instead of failing the open. Throwing here failed every later
						// export at its first reader (review NEW-9, 2026-10-01). Same retry as the
						// size constraints below; the second pass sees hw_de_supported == 0.
						ZmqLogger::Instance()->AppendDebugMethod(
							"FFmpegReader::Open (hardware device create failed, decoding in software)",
							"hw_de_av_device_type", (int) hw_de_av_device_type);
						openshot::GpuCounters::Add(openshot::GpuCounters::HardwareDecodeFallback);
						hw_de_supported = 0;
						retry_decode_open = 1;
						AV_FREE_CONTEXT(pCodecCtx);
						pCodecCtx = nullptr;
#if OPENSHOT_NVDEC_ON_DEVICE
						if (decode_stream) {
							openshot::CudaInterop::Instance().destroyStream(decode_stream);
							decode_stream = nullptr;
						}
#endif
						continue;
					}
				}
#endif // USE_HW_ACCEL

				// Disable per-frame threading for album arts
				// Using FF_THREAD_FRAME adds one frame decoding delay per thread,
				// but there's only one frame in this case.
				if (HasAlbumArt())
				{
					pCodecCtx->thread_type &= ~FF_THREAD_FRAME;
				}

				// Open video codec
				int avcodec_return = avcodec_open2(pCodecCtx, pCodec, &opts);
				if (avcodec_return < 0) {
					std::stringstream avcodec_error_msg;
					avcodec_error_msg << "A video codec was found, but could not be opened. Error: " << av_err2string(avcodec_return);
					throw InvalidCodec(avcodec_error_msg.str(), path);
				}

#if USE_HW_ACCEL
				if (hw_de_on && hw_de_supported) {
					AVHWFramesConstraints *constraints = NULL;
					void *hwconfig = NULL;
					hwconfig = av_hwdevice_hwconfig_alloc(hw_device_ctx);

// TODO: needs va_config!
#if ENABLE_VAAPI
					((AVVAAPIHWConfig *)hwconfig)->config_id = ((VAAPIDecodeContext *)(pCodecCtx->priv_data))->va_config;
					constraints = av_hwdevice_get_hwframe_constraints(hw_device_ctx,hwconfig);
#endif // ENABLE_VAAPI
					if (constraints) {
						if (pCodecCtx->coded_width < constraints->min_width  	||
								pCodecCtx->coded_height < constraints->min_height ||
								pCodecCtx->coded_width > constraints->max_width  	||
								pCodecCtx->coded_height > constraints->max_height) {
							ZmqLogger::Instance()->AppendDebugMethod("DIMENSIONS ARE TOO LARGE for hardware acceleration\n");
							hw_de_supported = 0;
							retry_decode_open = 1;
							AV_FREE_CONTEXT(pCodecCtx);
							if (hw_device_ctx) {
								av_buffer_unref(&hw_device_ctx);
								hw_device_ctx = NULL;
							}
						}
						else {
							// All is just peachy
							ZmqLogger::Instance()->AppendDebugMethod("\nDecode hardware acceleration is used\n", "Min width :", constraints->min_width, "Min Height :", constraints->min_height, "MaxWidth :", constraints->max_width, "MaxHeight :", constraints->max_height, "Frame width :", pCodecCtx->coded_width, "Frame height :", pCodecCtx->coded_height);
							retry_decode_open = 0;
						}
						av_hwframe_constraints_free(&constraints);
						if (hwconfig) {
							av_freep(&hwconfig);
						}
					}
					else {
						// No constraints to check against -- the case for every device but VAAPI,
						// NVDEC included. There used to be a fixed 1950x1100 cap here
						// (DE_LIMIT_*), which silently sent everything above 1080p to software
						// decode and hid that hardware decode was broken (W23). The decoder is the
						// authority on what it can do: one that refuses a stream fails before its
						// first frame, and ReopenWithoutHardwareDecode() takes it from there.
						ZmqLogger::Instance()->AppendDebugMethod("\nDecode hardware acceleration is used (no device constraints)\n", "Frame width :", pCodecCtx->coded_width, "Frame height :", pCodecCtx->coded_height);
						retry_decode_open = 0;
					}
				} // if hw_de_on && hw_de_supported
				else {
					ZmqLogger::Instance()->AppendDebugMethod("\nDecode in software is used\n");
				}
#else
				retry_decode_open = 0;
#endif // USE_HW_ACCEL
			} while (retry_decode_open); // retry_decode_open
			// Free options
			av_dict_free(&opts);

			// Update the File Info struct with video details (if a video stream is found)
			UpdateVideoInfo();
			// ---- sanity-check FPS when nb_frames & duration disagree
			if (info.has_video && info.duration > 0 && info.video_length > 0) {
				double fps_from_metadata = info.fps.ToDouble();
				double fps_from_stream   = info.video_length / info.duration;  // 1358 / 29.32 ≈ 46.3

				if (std::fabs(fps_from_metadata - fps_from_stream) > 0.5) {
					// container lied – trust the packets
					info.fps = Fraction(int(std::round(fps_from_stream)), 1);
					ZmqLogger::Instance()->AppendDebugMethod(
						"FFmpegReader::Open (corrected fps)",
						"fps_meta", fps_from_metadata,
						"fps_real", fps_from_stream);
				}
			}
			if (info.has_video &&
				!info.has_single_image &&        // ← skip still pictures
				info.video_length > 5 &&         // ← need enough frames to be reliable
				info.duration > 0.0) {
				double fps_meta   = info.fps.ToDouble();
				double fps_stream = info.video_length / info.duration;

				if (std::fabs(fps_meta - fps_stream) > 0.5) {
					info.fps = Fraction(int(std::round(fps_stream)), 1);
					ZmqLogger::Instance()->AppendDebugMethod(
						"FFmpegReader::Open (corrected fps)",
						"fps_meta", fps_meta,
						"fps_real", fps_stream);
				}
			}
		}

		// Is there an audio stream?
		if (audioStream != -1) {
			// Set the stream index
			info.audio_stream_index = audioStream;

			// Get a pointer to the codec context for the audio stream
			aStream = pFormatCtx->streams[audioStream];

			// Find the codec ID from stream
			AVCodecID codecId = AV_FIND_DECODER_CODEC_ID(aStream);

			// Get codec and codec context from stream
			const AVCodec *aCodec = avcodec_find_decoder(codecId);
			aCodecCtx = AV_GET_CODEC_CONTEXT(aStream, aCodec);

			// Audio encoding does not typically use more than 2 threads (most codecs use 1 thread)
			aCodecCtx->thread_count = std::min(FF_AUDIO_NUM_PROCESSORS, 2);

			if (aCodec == NULL) {
				throw InvalidCodec("A valid audio codec could not be found for this file.", path);
			}

			// Init options
			AVDictionary *opts = NULL;
			struct DictGuard { AVDictionary **d; ~DictGuard() { av_dict_free(d); } } opts_guard{&opts};
			av_dict_set(&opts, "strict", "experimental", 0);

			// Open audio codec
			if (avcodec_open2(aCodecCtx, aCodec, &opts) < 0)
				throw InvalidCodec("An audio codec was found, but could not be opened.", path);

			// Free options
			av_dict_free(&opts);

			// Update the File Info struct with audio details (if an audio stream is found)
			UpdateAudioInfo();
		}

		// Add format metadata (if any)
		AVDictionaryEntry *tag = NULL;
		while ((tag = av_dict_get(pFormatCtx->metadata, "", tag, AV_DICT_IGNORE_SUFFIX))) {
			QString str_key = tag->key;
			QString str_value = tag->value;
			info.metadata[str_key.toStdString()] = str_value.trimmed().toStdString();
		}

		// Process video stream side data (rotation, spherical metadata, etc)
		for (unsigned int i = 0; i < pFormatCtx->nb_streams; i++) {
			AVStream* st = pFormatCtx->streams[i];
			if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
				// Only inspect the first video stream
				for (int j = 0; j < st->nb_side_data; j++) {
					AVPacketSideData *sd = &st->side_data[j];

					// Handle rotation metadata (unchanged)
					if (sd->type == AV_PKT_DATA_DISPLAYMATRIX &&
						sd->size >= 9 * sizeof(int32_t) &&
						!info.metadata.count("rotate"))
					{
						double rotation = -av_display_rotation_get(
							reinterpret_cast<int32_t *>(sd->data));
						if (std::isnan(rotation)) rotation = 0;
						info.metadata["rotate"] = std::to_string(rotation);
					}
					// Handle spherical video metadata
					else if (sd->type == AV_PKT_DATA_SPHERICAL) {
						// Always mark as spherical
						info.metadata["spherical"] = "1";

						// Cast the raw bytes to an AVSphericalMapping
						const AVSphericalMapping* map =
							reinterpret_cast<const AVSphericalMapping*>(sd->data);

						// Projection enum → string
						const char* proj_name = av_spherical_projection_name(map->projection);
						info.metadata["spherical_projection"] = proj_name
							? proj_name
							: "unknown";

						// Convert 16.16 fixed-point to float degrees
						auto to_deg = [](int32_t v){
							return (double)v / 65536.0;
						};
						info.metadata["spherical_yaw"]   = std::to_string(to_deg(map->yaw));
						info.metadata["spherical_pitch"] = std::to_string(to_deg(map->pitch));
						info.metadata["spherical_roll"]  = std::to_string(to_deg(map->roll));
					}
				}
				break;
			}
		}

		// Init previous audio location to zero
		previous_packet_location.frame = -1;
		previous_packet_location.sample_start = 0;

		// Adjust cache size based on size of frame and audio
		const auto cacheFramesNum = Settings::Instance()->DISABLE_CACHING ? 1 : OPEN_MP_NUM_PROCESSORS;
		working_cache.SetMaxBytesFromInfo(cacheFramesNum * info.fps.ToDouble() * 2, info.width, info.height, info.sample_rate, info.channels);
		// Room for the read-ahead window too, or the worker's frames are evicted before they are
		// asked for and every one of them is decoded twice.
		const int read_ahead = std::max(0, Settings::Instance()->READ_AHEAD_FRAMES);
		final_cache.SetMaxBytesFromInfo(std::max(cacheFramesNum * 2, read_ahead + 2), info.width, info.height, info.sample_rate, info.channels);

		// Scan PTS for any offsets (i.e. non-zero starting streams). At least 1 stream must start at zero timestamp.
		// This method allows us to shift timestamps to ensure at least 1 stream is starting at zero.
		UpdatePTSOffset();

		// Override an invalid framerate
		if (info.fps.ToFloat() > 240.0f || (info.fps.num <= 0 || info.fps.den <= 0) || info.video_length <= 0) {
			// Calculate FPS, duration, video bit rate, and video length manually
			// by scanning through all the video stream packets
			CheckFPS();
		}

		// Audio the caller does not want is treated as absent: its packets are dropped unread
		// and frames are final as soon as the video stream is past them (see DecodeAudio()).
		// Before the Seek below, whose override keeps it through every reopen.
		if (!decode_audio)
			info.has_audio = false;

		// Mark as "open"
		is_open = true;

		// Seek back to beginning of file (if not already seeking). UpdatePTSOffset and CheckFPS
		// above read packets but decode none, so Seek can rewind the demuxer alone (see Seek).
		if (!is_seeking) {
			fresh_open = true;
			Seek(1);
			fresh_open = false;
		}
	}
}

void FFmpegReader::DecodeAudio(bool enable) {
	decode_audio = enable;
	if (is_open)
		info.has_audio = enable && audioStream != -1;
}

void FFmpegReader::Close() {
	// The worker first, and outside getFrameMutex: it may be waiting on that mutex to decode.
	StopReadAhead();

	// Close all objects, if reader is 'open'
	if (is_open) {
		// Prevent async calls to the following code
		const std::lock_guard<std::recursive_mutex> lock(getFrameMutex);

		// Mark as "closed"
		is_open = false;

		// Keep track of most recent packet
		AVPacket *recent_packet = packet;

		// Drain any packets from the decoder
		packet = NULL;
		int attempts = 0;
		int max_attempts = 128;
		// Close() runs from destructors (Clip::Close, the service's cleanup): nothing may escape
		// it. A decoder on a lost GPU throws (ErrorDecodingVideo) and has nothing left to drain;
		// it used to abort the process here, before the service could settle its exports.
		try {
			while (!openshot::CudaInterop::Lost() &&
				   packet_status.packets_decoded() < packet_status.packets_read() && attempts < max_attempts) {
				ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::Close (Drain decoder loop)",
														 "packets_read", packet_status.packets_read(),
														 "packets_decoded", packet_status.packets_decoded(),
														 "attempts", attempts);
				if (packet_status.video_decoded < packet_status.video_read) {
					ProcessVideoPacket(info.video_length);
				}
				if (packet_status.audio_decoded < packet_status.audio_read) {
					ProcessAudioPacket(info.video_length);
				}
				attempts++;
			}
		} catch (const std::exception& e) {
			ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::Close (drain stopped by an error)");
		}

		// Remove packet
		if (recent_packet) {
			RemoveAVPacket(recent_packet);
		}

		// Close the video codec -- one at a time, process-wide (HardwareCodecLock.h). A hardware
		// decoder is destroyed with its own stream drained and under the conversion sequence
		// lock, so no reader is between its copy and its submit while a decoder goes away.
		// (Not under a reader-writer lock around all decoding: readers wait on GPU work that
		// other readers have yet to submit, and with a writer queued those readers never get
		// in -- three exports hung that way, 2026-10-01.)
		// The interop images outlive the locks below on purpose (review P2, 2026-10-01): releasing
		// one drains the Vulkan queue and the interop's streams, and doing that under the
		// process-wide codec lock stalled every other export's codec opens and closes behind it.
		std::shared_ptr<openshot::GpuImage> released_luma, released_chroma;
		if (info.has_video) {
			const std::lock_guard<std::mutex> codec_lock(HardwareCodecMutex());
			std::unique_lock<std::mutex> sequence_guard(gConvertSequence, std::defer_lock);
#if USE_HW_ACCEL
			if (hw_de_on && hw_de_supported) {
#if OPENSHOT_NVDEC_ON_DEVICE
				if (hw_frames_on_device && decode_stream)
					openshot::CudaInterop::Instance().synchronizeStream(decode_stream);
#endif
				sequence_guard.lock();
			}
#endif
			if(avcodec_is_open(pCodecCtx)) {
				avcodec_flush_buffers(pCodecCtx);
			}
#if USE_HW_ACCEL
			// On a lost GPU, closing an NVDEC decoder or its CUDA device waits on the dead
			// context for ever (cuStreamSynchronize inside the driver): leak them instead, the
			// process is about to be restarted (2026-11-20).
			const bool leak_device = hw_de_on && openshot::CudaInterop::Lost();
			if (leak_device) {
				pCodecCtx = nullptr;
				hw_device_ctx = NULL;
			}
#endif
			if (pCodecCtx)
				AV_FREE_CONTEXT(pCodecCtx);
#if USE_HW_ACCEL
			if (hw_de_on) {
				if (hw_device_ctx) {
					av_buffer_unref(&hw_device_ctx);
					hw_device_ctx = NULL;
				}
			}
			hw_frames_on_device = false;
#if OPENSHOT_NVDEC_ON_DEVICE
			// After the decoder is gone (above): nothing else queues on it. Before the images
			// (review C6): the last copy into them ran on this stream, and destroyStream drains it.
			if (decode_stream) {
				openshot::CudaInterop::Instance().destroyStream(decode_stream);
				decode_stream = nullptr;
			}
#endif
			released_luma = std::move(device_luma);
			released_chroma = std::move(device_chroma);
#endif // USE_HW_ACCEL
			if (img_convert_ctx) {
				sws_freeContext(img_convert_ctx);
				img_convert_ctx = nullptr;
			}
			if (pFrameRGB_cached) {
				AV_FREE_FRAME(&pFrameRGB_cached);
			}
		}
		released_luma.reset();
		released_chroma.reset();

		// Close the audio codec. By what was opened, not by info.has_audio: a reader with
		// DecodeAudio(false) opens the codec and then reports has_audio false, and keying on the
		// flag leaked one AVCodecContext per Open()/Close() cycle (2026-10-01).
		if (aCodecCtx) {
			if(avcodec_is_open(aCodecCtx)) {
				avcodec_flush_buffers(aCodecCtx);
			}
			AV_FREE_CONTEXT(aCodecCtx);
			aCodecCtx = nullptr;
		}
		if (avr_ctx) {
			SWR_CLOSE(avr_ctx);
			SWR_FREE(&avr_ctx);
			avr_ctx = nullptr;
		}

		// Clear final cache
		final_cache.Clear();
		working_cache.Clear();

		// Close the video file
		avformat_close_input(&pFormatCtx);
		av_freep(&pFormatCtx);

		// Reset some variables
		last_frame = 0;
		hold_packet = false;
		largest_frame_processed = 0;
		seek_audio_frame_found = 0;
		seek_video_frame_found = 0;
		current_video_frame = 0;
		last_video_frame.reset();
	}
}

bool FFmpegReader::HasAlbumArt() {
	// Check if the video stream we use is an attached picture
	// This won't return true if the file has a cover image as a secondary stream
	// like an MKV file with an attached image file
	return pFormatCtx && videoStream >= 0 && pFormatCtx->streams[videoStream]
		&& (pFormatCtx->streams[videoStream]->disposition & AV_DISPOSITION_ATTACHED_PIC);
}

double FFmpegReader::PickDurationSeconds() const {
	auto has_value = [](double value) { return value > 0.0; };

	switch (duration_strategy) {
		case DurationStrategy::VideoPreferred:
			if (has_value(video_stream_duration_seconds))
				return video_stream_duration_seconds;
			if (has_value(audio_stream_duration_seconds))
				return audio_stream_duration_seconds;
			if (has_value(format_duration_seconds))
				return format_duration_seconds;
			break;
		case DurationStrategy::AudioPreferred:
			if (has_value(audio_stream_duration_seconds))
				return audio_stream_duration_seconds;
			if (has_value(video_stream_duration_seconds))
				return video_stream_duration_seconds;
			if (has_value(format_duration_seconds))
				return format_duration_seconds;
			break;
		case DurationStrategy::LongestStream:
		default:
			{
				double longest = 0.0;
				if (has_value(video_stream_duration_seconds))
					longest = std::max(longest, video_stream_duration_seconds);
				if (has_value(audio_stream_duration_seconds))
					longest = std::max(longest, audio_stream_duration_seconds);
				if (has_value(format_duration_seconds))
					longest = std::max(longest, format_duration_seconds);
				if (has_value(longest))
					return longest;
			}
			break;
	}

	if (has_value(format_duration_seconds))
		return format_duration_seconds;
	if (has_value(inferred_duration_seconds))
		return inferred_duration_seconds;

	return 0.0;
}

void FFmpegReader::ApplyDurationStrategy() {
	const double fps_value = info.fps.ToDouble();
	const double chosen_seconds = PickDurationSeconds();

	if (chosen_seconds <= 0.0 || fps_value <= 0.0) {
		info.duration = 0.0f;
		info.video_length = 0;
		is_duration_known = false;
		return;
	}

	const int64_t frames = static_cast<int64_t>(std::llround(chosen_seconds * fps_value));
	if (frames <= 0) {
		info.duration = 0.0f;
		info.video_length = 0;
		is_duration_known = false;
		return;
	}

	info.video_length = frames;
	info.duration = static_cast<float>(static_cast<double>(frames) / fps_value);
	is_duration_known = true;
}

void FFmpegReader::UpdateAudioInfo() {
	// Set default audio channel layout (if needed)
#if HAVE_CH_LAYOUT
	if (!av_channel_layout_check(&(AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->ch_layout)))
		AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->ch_layout = (AVChannelLayout) AV_CHANNEL_LAYOUT_STEREO;
#else
	if (AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->channel_layout == 0)
		AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->channel_layout = av_get_default_channel_layout(AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->channels);
#endif

	if (info.sample_rate > 0) {
		// Skip init - if info struct already populated
		return;
	}

	// Set values of FileInfo struct
	info.has_audio = true;
	info.file_size = pFormatCtx->pb ? avio_size(pFormatCtx->pb) : -1;
	info.acodec = aCodecCtx->codec->name;
#if HAVE_CH_LAYOUT
	info.channels = AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->ch_layout.nb_channels;
	info.channel_layout = (ChannelLayout) AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->ch_layout.u.mask;
#else
	info.channels = AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->channels;
	info.channel_layout = (ChannelLayout) AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->channel_layout;
#endif

	// If channel layout is not set, guess based on the number of channels
	if (info.channel_layout == 0) {
		if (info.channels == 1) {
			info.channel_layout = openshot::LAYOUT_MONO;
		} else if (info.channels == 2) {
			info.channel_layout = openshot::LAYOUT_STEREO;
		}
	}

	info.sample_rate = AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->sample_rate;
	info.audio_bit_rate = AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->bit_rate;
	if (info.audio_bit_rate <= 0) {
		// Get bitrate from format
		info.audio_bit_rate = pFormatCtx->bit_rate;
	}

	// Set audio timebase
	info.audio_timebase.num = aStream->time_base.num;
	info.audio_timebase.den = aStream->time_base.den;

	// Get timebase of audio stream (if valid) and greater than the current duration
	if (aStream->duration > 0 && aStream->duration > info.duration) {
		// Get duration from audio stream
		info.duration = aStream->duration * info.audio_timebase.ToDouble();
	} else if (pFormatCtx->duration > 0 && info.duration <= 0.0f) {
		// Use the format's duration
		info.duration = float(pFormatCtx->duration) / AV_TIME_BASE;
	}

	// Calculate duration from filesize and bitrate (if any)
	if (info.duration <= 0.0f && info.video_bit_rate > 0 && info.file_size > 0) {
		// Estimate from bitrate, total bytes, and framerate
		info.duration = float(info.file_size) / info.video_bit_rate;
	}

	// Check for an invalid video length
	if (info.has_video && info.video_length <= 0) {
		// Calculate the video length from the audio duration
		info.video_length = info.duration * info.fps.ToDouble();
	}

	// Set video timebase (if no video stream was found)
	if (!info.has_video) {
		// Set a few important default video settings (so audio can be divided into frames)
		info.fps.num = 24;
		info.fps.den = 1;
		info.video_timebase.num = 1;
		info.video_timebase.den = 24;
		info.video_length = info.duration * info.fps.ToDouble();
		info.width = 720;
		info.height = 480;

		// Use timeline to set correct width & height (if any)
		Clip *parent = static_cast<Clip *>(ParentClip());
		if (parent) {
			if (parent->ParentTimeline()) {
				// Set max width/height based on parent clip's timeline (if attached to a timeline)
				info.width = parent->ParentTimeline()->preview_width;
				info.height = parent->ParentTimeline()->preview_height;
			}
		}
	}

	// Fix invalid video lengths for certain types of files (MP3 for example)
	if (info.has_video && ((info.duration * info.fps.ToDouble()) - info.video_length > 60)) {
		info.video_length = info.duration * info.fps.ToDouble();
	}

	// Add audio metadata (if any found)
	AVDictionaryEntry *tag = NULL;
	while ((tag = av_dict_get(aStream->metadata, "", tag, AV_DICT_IGNORE_SUFFIX))) {
		QString str_key = tag->key;
		QString str_value = tag->value;
		info.metadata[str_key.toStdString()] = str_value.trimmed().toStdString();
	}
}

void FFmpegReader::UpdateVideoInfo() {
	if (info.vcodec.length() > 0) {
		// Skip init - if info struct already populated
		return;
	}

	// Set values of FileInfo struct
	info.has_video = true;
	info.file_size = pFormatCtx->pb ? avio_size(pFormatCtx->pb) : -1;
	info.height = AV_GET_CODEC_ATTRIBUTES(pStream, pCodecCtx)->height;
	info.width = AV_GET_CODEC_ATTRIBUTES(pStream, pCodecCtx)->width;
	info.vcodec = pCodecCtx->codec->name;
	info.video_bit_rate = (pFormatCtx->bit_rate / 8);

	// Frame rate from the container and codec
	AVRational framerate = av_guess_frame_rate(pFormatCtx, pStream, NULL);
	if (!check_fps) {
		info.fps.num = framerate.num;
		info.fps.den = framerate.den;
	}

	ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::UpdateVideoInfo", "info.fps.num", info.fps.num, "info.fps.den", info.fps.den);

	// TODO: remove excessive debug info in the next releases
	// The debug info below is just for comparison and troubleshooting on users side during the transition period
	ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::UpdateVideoInfo (pStream->avg_frame_rate)", "num", pStream->avg_frame_rate.num, "den", pStream->avg_frame_rate.den);

	if (pStream->sample_aspect_ratio.num != 0) {
		info.pixel_ratio.num = pStream->sample_aspect_ratio.num;
		info.pixel_ratio.den = pStream->sample_aspect_ratio.den;
	} else if (AV_GET_CODEC_ATTRIBUTES(pStream, pCodecCtx)->sample_aspect_ratio.num != 0) {
		info.pixel_ratio.num = AV_GET_CODEC_ATTRIBUTES(pStream, pCodecCtx)->sample_aspect_ratio.num;
		info.pixel_ratio.den = AV_GET_CODEC_ATTRIBUTES(pStream, pCodecCtx)->sample_aspect_ratio.den;
	} else {
		info.pixel_ratio.num = 1;
		info.pixel_ratio.den = 1;
	}
	info.pixel_format = AV_GET_CODEC_PIXEL_FORMAT(pStream, pCodecCtx);

	// Calculate the DAR (display aspect ratio)
	Fraction size(info.width * info.pixel_ratio.num, info.height * info.pixel_ratio.den);

	// Reduce size fraction
	size.Reduce();

	// Set the ratio based on the reduced fraction
	info.display_ratio.num = size.num;
	info.display_ratio.den = size.den;

	// Get scan type and order from codec context/params
	if (!check_interlace) {
		check_interlace = true;
		AVFieldOrder field_order = AV_GET_CODEC_ATTRIBUTES(pStream, pCodecCtx)->field_order;
		switch(field_order) {
			case AV_FIELD_PROGRESSIVE:
				info.interlaced_frame = false;
				break;
			case AV_FIELD_TT:
			case AV_FIELD_TB:
				info.interlaced_frame = true;
				info.top_field_first = true;
				break;
			case AV_FIELD_BT:
			case AV_FIELD_BB:
				info.interlaced_frame = true;
				info.top_field_first = false;
				break;
			case AV_FIELD_UNKNOWN:
				// Check again later?
				check_interlace = false;
				break;
		}
		// check_interlace will prevent these checks being repeated,
		// unless it was cleared because we got an AV_FIELD_UNKNOWN response.
	}

	// Set the video timebase
	info.video_timebase.num = pStream->time_base.num;
	info.video_timebase.den = pStream->time_base.den;

	// Set the duration in seconds, and video length (# of frames)
	info.duration = pStream->duration * info.video_timebase.ToDouble();

	// Check for valid duration (if found)
	if (info.duration <= 0.0f && pFormatCtx->duration >= 0) {
		// Use the format's duration
		info.duration = float(pFormatCtx->duration) / AV_TIME_BASE;
	}

	// Calculate duration from filesize and bitrate (if any)
	if (info.duration <= 0.0f && info.video_bit_rate > 0 && info.file_size > 0) {
		// Estimate from bitrate, total bytes, and framerate
		info.duration = float(info.file_size) / info.video_bit_rate;
	}

	// Certain "image" formats do not have a valid duration
	if (info.duration <= 0.0f && pStream->duration == AV_NOPTS_VALUE && pFormatCtx->duration == AV_NOPTS_VALUE) {
		// Force an "image" duration
		info.duration = 60 * 60 * 1;  // 1 hour duration
		info.video_length = 1;
		info.has_single_image = true;
	}

	// Get the # of video frames (if found in stream)
	// Only set this 1 time (this method can be called multiple times)
	if (pStream->nb_frames > 0 && info.video_length <= 0)
	{
		info.video_length = pStream->nb_frames;

		// If the file format is animated GIF, override the video_length to be (duration * fps) rounded.
		if (pFormatCtx && pFormatCtx->iformat && strcmp(pFormatCtx->iformat->name, "gif") == 0)
		{
			if (pStream->nb_frames > 1) {
				// Animated gif (nb_frames does not take into delays and gaps)
				info.video_length = round(info.duration * info.fps.ToDouble());
			} else {
				// Static non-animated gif (set a default duration)
				info.duration = 10.0;
			}
		}
	}

	// No duration found in stream of file
	if (info.duration <= 0.0f) {
		// No duration is found in the video stream
		info.duration = -1;
		info.video_length = -1;
		is_duration_known = false;
	} else {
		// Yes, a duration was found
		is_duration_known = true;

		// Calculate number of frames (if not already found in metadata)
		// Only set this 1 time (this method can be called multiple times)
		if (info.video_length <= 0) {
			info.video_length = round(info.duration * info.fps.ToDouble());
		}
	}

	// Add video metadata (if any)
	AVDictionaryEntry *tag = NULL;
	while ((tag = av_dict_get(pStream->metadata, "", tag, AV_DICT_IGNORE_SUFFIX))) {
		QString str_key = tag->key;
		QString str_value = tag->value;
		info.metadata[str_key.toStdString()] = str_value.trimmed().toStdString();
	}

	info.has_alpha = ffmpeg_has_alpha(AV_GET_CODEC_PIXEL_FORMAT(pStream, pCodecCtx), pStream);
}

void FFmpegReader::UpdateOrientedVideoInfo() {
	if (!ApplyOrientationMetadata() || !info.has_video)
		return;

	if (source_width <= 0 || source_height <= 0) {
		source_width = info.width;
		source_height = info.height;
	}
	if (source_width <= 0 || source_height <= 0)
		return;

	source_rotation = 0.0;
	const auto rotate_meta = info.metadata.find("rotate");
	if (rotate_meta != info.metadata.end())
		source_rotation = strtod(rotate_meta->second.c_str(), nullptr);

	const double radians = source_rotation * M_PI / 180.0;
	const int oriented_width = static_cast<int>(std::round(
		std::fabs(source_width * std::cos(radians)) +
		std::fabs(source_height * std::sin(radians))));
	const int oriented_height = static_cast<int>(std::round(
		std::fabs(source_width * std::sin(radians)) +
		std::fabs(source_height * std::cos(radians))));

	if (oriented_width > 0 && oriented_height > 0) {
		info.width = oriented_width;
		info.height = oriented_height;

		Fraction size(info.width * info.pixel_ratio.num, info.height * info.pixel_ratio.den);
		size.Reduce();
		info.display_ratio.num = size.num;
		info.display_ratio.den = size.den;
	}
}

void FFmpegReader::ApplyFrameOrientation(std::shared_ptr<openshot::Frame> frame) {
	if (!ApplyOrientationMetadata() || std::fabs(source_rotation) < 0.0001 || !frame || !frame->has_image_data)
		return;

	auto image = frame->GetImage();
	if (!image || image->isNull())
		return;

	QImage oriented = image->transformed(QTransform().rotate(source_rotation), Qt::SmoothTransformation);
	frame->AddImage(std::make_shared<QImage>(oriented));
}

bool FFmpegReader::GetIsDurationKnown() {
	return this->is_duration_known;
}

namespace {

/// A cached frame is only usable if this thread can actually read its pixels.
///
/// A GPU-backed frame's surface belongs to the recorder that made it, and recorders are per
/// thread; it also dies with the device. A cached frame that fails either test is dropped so the
/// caller decodes it again rather than reading a surface it does not own. Costs a re-decode in a
/// case the render path does not hit -- Timeline -> Clip -> reader is one thread -- and is what
/// makes handing out GPU frames safe for the callers that are not.
// A frame the stream has no picture for (a gap, a variable-frame-rate webm) repeats the previous
// one. A GPU-backed previous frame shares its surface, as Frame's copy constructor and FrameMapper
// do -- nothing draws into a frame's backing after the fact -- instead of being read back for a
// copy (which also flattened the cached frame it came from).
void copyPicture(openshot::Frame& to, openshot::Frame& from) {
	if (from.IsGpuBacked()) {
		const std::shared_ptr<openshot::GpuFrame>& gpu = from.GpuBacking();
		if (gpu && gpu->ownedByThisThread()) {
			to.AttachGpuFrame(gpu);
			return;
		}
	}
	to.AddImage(std::make_shared<QImage>(from.GetImage()->copy()));
}

bool cachedFrameIsUsable(const std::shared_ptr<openshot::Frame>& frame) {
	if (!frame || !frame->IsGpuBacked())
		return true;
	const std::shared_ptr<openshot::GpuFrame>& gpu = frame->GpuBacking();
	return gpu && gpu->ownedByThisThread();
}

}   // namespace

// A step back larger than this is a jump (a seek), not backwards playback. Reversed clips step by
// their speed: 2 at 2x, 5 at a ramp's 5x ceiling.
constexpr int64_t kMaxBackwardStep = 8;

std::shared_ptr<Frame> FFmpegReader::GetFrame(int64_t requested_frame) {
	// The window follows the caller: record where it is before decoding, so a worker that is
	// about to start on a frame behind a seek can see that it no longer wants it.
	int64_t previous = 0;
	bool backwards = false;
	{
		const std::lock_guard<std::mutex> lock(read_ahead_mutex);
		read_ahead_requested = requested_frame;
		previous = last_requested;
		last_requested = requested_frame;
		// Two steps back in a row before a reader counts as reversed, so that a forward reader
		// asked for one frame out of order never decodes a block. A repeat keeps the direction.
		if (previous > 0 && requested_frame < previous && previous - requested_frame <= kMaxBackwardStep)
			++backward_steps;
		else if (requested_frame != previous)
			backward_steps = 0;
		backwards = backward_steps >= 2 && Settings::Instance()->REVERSE_DECODE_MB > 0 && enable_seek;
	}
	if (backwards) {
		// No read-ahead: it decodes the frames after this one, which a reversed clip is done with.
		std::shared_ptr<Frame> frame = DecodeBackwards(requested_frame);
		if (frame)
			return frame;
	}
	std::shared_ptr<Frame> frame = DecodeFrame(requested_frame);
	ScheduleReadAhead(requested_frame);
	return frame;
}

// Frames per backwards block: as many decoded frames as fit in REVERSE_DECODE_MB. The frames are
// the reader's output size (prescaled to the timeline), which the frame the caller had before
// this one tells; the stream's own size is the fallback.
int FFmpegReader::ReverseBlockFrames(int64_t previous_frame) {
	int64_t width = info.width, height = info.height;
	if (auto sample = final_cache.GetFrame(previous_frame)) {
		if (sample->GetWidth() > 1 && sample->GetHeight() > 1) {
			width = sample->GetWidth();
			height = sample->GetHeight();
		}
	}
	const int64_t frame_bytes = std::max<int64_t>(1, width * height * 4);
	const int64_t budget = static_cast<int64_t>(Settings::Instance()->REVERSE_DECODE_MB) * 1024 * 1024;
	return static_cast<int>(std::clamp<int64_t>(budget / frame_bytes, 8, 240));
}

// Backwards playback: decode the block of frames that ends at the requested one, forward from a
// single seek, into final_cache; the requests that follow (requested - 1, - 2, ...) are then cache
// hits until the block runs out. Frames after the requested one are dropped as the caller passes
// them, so the cache holds about one block.
std::shared_ptr<Frame> FFmpegReader::DecodeBackwards(int64_t requested_frame) {
	if (requested_frame < 1)
		requested_frame = 1;
	if (requested_frame > info.video_length && is_duration_known)
		requested_frame = info.video_length;

	const std::lock_guard<std::recursive_mutex> lock(getFrameMutex);
	std::shared_ptr<Frame> frame = final_cache.GetFrame(requested_frame);
	if (frame && !cachedFrameIsUsable(frame)) {
		final_cache.Remove(requested_frame);
		frame.reset();
	}
	if (!frame) {
		const int block = ReverseBlockFrames(requested_frame + 1);
		// Room for the whole block, or its first frames are evicted before they are asked for.
		const int cacheFramesNum = Settings::Instance()->DISABLE_CACHING ? 1 : OPEN_MP_NUM_PROCESSORS;
		const int read_ahead = std::max(0, Settings::Instance()->READ_AHEAD_FRAMES);
		final_cache.SetMaxBytesFromInfo(std::max(cacheFramesNum * 2, read_ahead + 2) + block + 8,
			info.width, info.height, info.sample_rate, info.channels);

		const int64_t first = std::max<int64_t>(1, requested_frame - block + 1);
		ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::DecodeBackwards",
			"requested_frame", requested_frame, "first", first, "block", block);
		// DecodeFrame seeks for the first (it is behind the stream) and walks the stream for the
		// rest, each into final_cache.
		for (int64_t number = first; number <= requested_frame; ++number) {
			std::shared_ptr<Frame> decoded = DecodeFrame(number);
			if (number == requested_frame)
				frame = decoded;
		}
	}
	// Played: everything after this frame, bar a few a slow clip asks for again.
	final_cache.Remove(requested_frame + kMaxBackwardStep + 1, std::numeric_limits<int64_t>::max());
	return frame;
}

// Frames that live in host memory only: a GPU-decoded frame belongs to the recorder of the thread
// that made it, so one decoded on the worker would be unusable on the caller's thread and
// cachedFrameIsUsable() would throw it away.
//
// With GPU decode on that is still most streams, but not all: one NVDEC is not asked to decode and
// whose layout GpuYuv does not convert -- the ProRes 4444 watermark every export carries, say --
// goes through swscale into host memory whatever the switch says, and used to decode on the
// compositing thread for nothing. Conservative on purpose: any stream that could reach the GPU
// (NVDEC, or a layout GpuYuv::Supports) keeps read-ahead off, and if one ever did, the frame
// would only be dropped and decoded again by cachedFrameIsUsable().
bool FFmpegReader::ReadAheadApplies() const {
	if (Settings::Instance()->READ_AHEAD_FRAMES <= 0 || !info.has_video)
		return false;
	if (!(Settings::Instance()->GPU_DECODE && openshot::GpuDevice::Instance().available()))
		return true;
#if USE_HW_ACCEL
	if (hw_de_on && hw_de_supported)
		return false;
#endif
	return !openshot::GpuYuv::Supports(info.pixel_format);
}

void FFmpegReader::ScheduleReadAhead(int64_t requested_frame) {
	if (!is_open || !ReadAheadApplies())
		return;
	{
		const std::lock_guard<std::mutex> lock(read_ahead_mutex);
		read_ahead_requested = requested_frame;
		read_ahead_depth = Settings::Instance()->READ_AHEAD_FRAMES;
		read_ahead_stop = false;
	}
	if (read_ahead_thread.joinable() && !read_ahead_running) {
		read_ahead_thread.join();   // one that stopped itself (it reached Close(); see below)
	}
	if (!read_ahead_thread.joinable()) {
		read_ahead_running = true;
		read_ahead_thread = std::thread([this, block = openshot::GpuCounters::ThreadBlock()] {
			const openshot::GpuCounters::Inherit attribution(block);   // the opening export's counters
			ReadAheadLoop();
		});
	}
	read_ahead_wake.notify_one();
}

void FFmpegReader::StopReadAhead() {
	{
		const std::lock_guard<std::mutex> lock(read_ahead_mutex);
		read_ahead_stop = true;
	}
	read_ahead_wake.notify_one();
	// The worker itself can get here -- a decode failure reopens the reader through Close() --
	// and cannot join itself. It sees the flag and exits; ScheduleReadAhead reaps it.
	if (read_ahead_thread.joinable() && read_ahead_thread.get_id() != std::this_thread::get_id()) {
		read_ahead_thread.join();
		read_ahead_stop = false;
	}
}

void FFmpegReader::ReadAheadLoop() {
	int64_t done_through = 0;   // the last frame this worker made sure of
	struct Running {
		std::atomic<bool>& flag;
		~Running() { flag = false; }
	} running{read_ahead_running};
	std::unique_lock<std::mutex> lock(read_ahead_mutex);
	while (true) {
		// Next frame the window wants: after the caller, after what is already done.
		const auto wanted = [&]() -> int64_t {
			const int64_t first = std::max(read_ahead_requested, done_through) + 1;
			const int64_t last = std::min<int64_t>(read_ahead_requested + read_ahead_depth,
												   info.video_length);
			return first <= last ? first : 0;
		};
		read_ahead_wake.wait(lock, [&] { return read_ahead_stop || wanted() != 0; });
		if (read_ahead_stop)
			return;
		const int64_t frame_number = wanted();
		lock.unlock();

		// getFrameMutex without blocking on it: Close() can be called with it held (the
		// hardware-decode fallback reopens the reader from inside a decode) and then joins this
		// thread, which must not be parked on that very mutex.
		bool locked = false;
		while (!(locked = getFrameMutex.try_lock())) {
			{
				const std::lock_guard<std::mutex> check(read_ahead_mutex);
				if (read_ahead_stop)
					break;
			}
			std::this_thread::sleep_for(std::chrono::microseconds(200));
		}
		if (!locked) {
			lock.lock();
			continue;   // stopping; the wait at the top returns
		}
		{
			const std::lock_guard<std::recursive_mutex> held(getFrameMutex, std::adopt_lock);
			// Re-checked under the lock: the caller may have seeked while we waited for it,
			// and decoding a frame behind it would seek the stream back.
			int64_t caller = 0;
			{
				const std::lock_guard<std::mutex> check(read_ahead_mutex);
				caller = read_ahead_requested;
			}
			if (is_open && frame_number > caller && !final_cache.GetFrame(frame_number)) {
				try {
					DecodeFrame(frame_number);
				} catch (...) {
					// Nothing may escape a thread. The caller asks for this frame itself in a
					// moment and gets the same error where it can handle it.
					ZmqLogger::Instance()->AppendDebugMethod(
						"FFmpegReader::ReadAheadLoop (decode failed; the caller will retry)",
						"frame", (float) frame_number);
				}
			}
		}

		lock.lock();
		// A seek backwards leaves done_through ahead of the caller; start again from it.
		done_through = frame_number < read_ahead_requested ? read_ahead_requested : frame_number;
	}
}

std::shared_ptr<Frame> FFmpegReader::DecodeFrame(int64_t requested_frame) {
	// Check for open reader (or throw exception)
	if (!is_open)
		throw ReaderClosed("The FFmpegReader is closed.  Call Open() before calling this method.", path);

	// Adjust for a requested frame that is too small or too large
	if (requested_frame < 1)
		requested_frame = 1;
	if (requested_frame > info.video_length && is_duration_known)
		requested_frame = info.video_length;
	if (info.has_video && info.video_length == 0)
		// Invalid duration of video file
		throw InvalidFile("Could not detect the duration of the video or audio stream.", path);

	// Debug output
	ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::GetFrame", "requested_frame", requested_frame, "last_frame", last_frame);

	// Check the cache for this frame
	std::shared_ptr<Frame> frame = final_cache.GetFrame(requested_frame);
	if (frame && !cachedFrameIsUsable(frame)) {
		final_cache.Remove(requested_frame);
		frame.reset();
	}
	if (frame) {
		// Debug output
		ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::GetFrame", "returned cached frame", requested_frame);

		// Return the cached frame
		return frame;
	} else {

		// Prevent async calls to the remainder of this code
		const std::lock_guard<std::recursive_mutex> lock(getFrameMutex);

		// Check the cache a 2nd time (due to the potential previous lock)
		frame = final_cache.GetFrame(requested_frame);
		if (frame && !cachedFrameIsUsable(frame)) {
			final_cache.Remove(requested_frame);
			frame.reset();
		}
		if (frame) {
			// Debug output
			ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::GetFrame", "returned cached frame on 2nd look", requested_frame);

		} else {
			// Frame is not in cache
			// Reset seek count
			seek_count = 0;

			// Are we within X frames of the requested frame?
			int64_t diff = requested_frame - last_frame;
			if (diff >= 1 && diff <= 20) {
				// Continue walking the stream
				frame = ReadStream(requested_frame);
			} else {
				// Greater than 30 frames away, or backwards, we need to seek to the nearest key frame
				if (enable_seek) {
					// Only seek if enabled
					Seek(requested_frame);

				} else if (!enable_seek && diff < 0) {
					// Start over, since we can't seek, and the requested frame is smaller than our position
					// Since we are seeking to frame 1, this actually just closes/re-opens the reader
					Seek(1);
				}

				// Then continue walking the stream
				frame = ReadStream(requested_frame);
			}
		}
		return frame;
	}
}

// Read the stream until we find the requested Frame
std::shared_ptr<Frame> FFmpegReader::ReadStream(int64_t requested_frame) {
	// Allocate video frame
	bool check_seek = false;
	int packet_error = -1;
	const int max_retries = 1000;
	int retry_count = 0;

	// Debug output
	ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::ReadStream", "requested_frame", requested_frame, "OPEN_MP_NUM_PROCESSORS", OPEN_MP_NUM_PROCESSORS);

	// Loop through the stream until the correct frame is found
	while (true) {
		if (retry_count++ > max_retries) {
			ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::ReadStream", "Max retries reached, aborting to prevent infinite loop");
			break;
		}

		// Check if working frames are 'finished'
		if (!is_seeking) {
			// Check for final frames
			CheckWorkingFrames(requested_frame);
		}

		// Check if requested 'final' frame is available (and break out of loop if found)
		bool is_cache_found = (final_cache.GetFrame(requested_frame) != NULL);
		if (is_cache_found) {
			break;
		}

		if (!hold_packet || !packet) {
			// Get the next packet
			packet_error = GetNextPacket();
			if (packet_error == AVERROR(EAGAIN)) {
				ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::ReadStream", "GetNextPacket returned EAGAIN, retrying...");
				continue;
			}
			if (packet_error < 0 && !packet) {
				// No more packets to be found
				packet_status.packets_eof = true;
			}
		}

		// Debug output
		ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::ReadStream (GetNextPacket)", "requested_frame", requested_frame,"packets_read", packet_status.packets_read(), "packets_decoded", packet_status.packets_decoded(), "is_seeking", is_seeking);

		// Check the status of a seek (if any)
		if (is_seeking) {
			check_seek = CheckSeek(false);
		} else {
			check_seek = false;
		}

		if (check_seek) {
			// Packet may become NULL on Close inside Seek if CheckSeek returns false
			// Jump to the next iteration of this loop
			continue;
		}

		// Video packet
		if ((info.has_video && packet && packet->stream_index == videoStream) ||
			(info.has_video && packet_status.video_decoded < packet_status.video_read) ||
			(info.has_video && !packet && !packet_status.video_eof)) {
			// Process Video Packet
			ProcessVideoPacket(requested_frame);
			// A stream the hardware decoder refuses (three AVERROR_INVALIDDATA before its first
			// frame) reopens in software here. The call was lost between upstream's d0ef5961 and
			// this fork, so the fallback the comments promised never ran (review C7, 2026-10-01).
			if (ReopenWithoutHardwareDecode(requested_frame))
				continue;
		}
		// Audio packet
		if ((info.has_audio && packet && packet->stream_index == audioStream) ||
			(info.has_audio && !packet && packet_status.audio_decoded < packet_status.audio_read) ||
			(info.has_audio && !packet && !packet_status.audio_eof)) {
			// Process Audio Packet
			ProcessAudioPacket(requested_frame);
		}

		// Remove unused packets (sometimes we purposely ignore video or audio packets,
		// if the has_video or has_audio properties are manually overridden)
		if ((!info.has_video && packet && packet->stream_index == videoStream) ||
			(!info.has_audio && packet && packet->stream_index == audioStream)) {
			// Keep track of deleted packet counts
			if (packet->stream_index == videoStream) {
				packet_status.video_decoded++;
			} else if (packet->stream_index == audioStream) {
				packet_status.audio_decoded++;
			}

			// Remove unused packets (sometimes we purposely ignore video or audio packets,
			// if the has_video or has_audio properties are manually overridden)
			RemoveAVPacket(packet);
			packet = NULL;
		}

		// Determine end-of-stream (waiting until final decoder threads finish)
		// Force end-of-stream in some situations
		packet_status.end_of_file = packet_status.packets_eof && packet_status.video_eof &&  (info.has_audio ? packet_status.audio_eof : true);
		if ((packet_status.packets_eof && packet_status.packets_read() == packet_status.packets_decoded()) || packet_status.end_of_file) {
			// Force EOF (end of file) variables to true, if decoder does not support EOF detection.
			// If we have no more packets, and all known packets have been decoded
			ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::ReadStream (force EOF)", "packets_read", packet_status.packets_read(), "packets_decoded", packet_status.packets_decoded(), "packets_eof", packet_status.packets_eof, "video_eof", packet_status.video_eof, "audio_eof", packet_status.audio_eof, "end_of_file", packet_status.end_of_file);
			if (!packet_status.video_eof) {
				packet_status.video_eof = true;
			}
			if (!packet_status.audio_eof) {
				packet_status.audio_eof = true;
			}
			packet_status.end_of_file = true;
			break;
		}
	} // end while

	// Debug output
	ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::ReadStream (Completed)",
										  "packets_read", packet_status.packets_read(),
										  "packets_decoded", packet_status.packets_decoded(),
										  "end_of_file", packet_status.end_of_file,
										  "largest_frame_processed", largest_frame_processed,
										  "Working Cache Count", working_cache.Count());

	// Have we reached end-of-stream (or the final frame)?
	if (!packet_status.end_of_file && requested_frame >= info.video_length) {
		// Force end-of-stream
		packet_status.end_of_file = true;
	}
	if (packet_status.end_of_file) {
		// Mark any other working frames as 'finished'
		CheckWorkingFrames(requested_frame);
	}

	// Return requested frame (if found)
	std::shared_ptr<Frame> frame = final_cache.GetFrame(requested_frame);
	if (frame)
		// Return prepared frame
		return frame;
	else {

		// Check if largest frame is still cached
		frame = final_cache.GetFrame(largest_frame_processed);
		int samples_in_frame = Frame::GetSamplesPerFrame(requested_frame, info.fps,
														 info.sample_rate, info.channels);
		if (frame) {
			// Copy and return the largest processed frame (assuming it was the last in the video file)
			std::shared_ptr<Frame> f = CreateFrame(largest_frame_processed);

			// Use solid color (if no image data found)
			if (!frame->has_image_data) {
				// Use solid black frame if no image data available
				f->AddColor(info.width, info.height, "#000");
			}
			// Silence audio data (if any), since we are repeating the last frame
			frame->AddAudioSilence(samples_in_frame);

			return frame;
		} else {
			// The largest processed frame is no longer in cache, return a blank frame
			std::shared_ptr<Frame> f = CreateFrame(largest_frame_processed);
			f->AddColor(info.width, info.height, "#000");
			f->AddAudioSilence(samples_in_frame);
			return f;
		}
	}

}

// Get the next packet (if any)
int FFmpegReader::GetNextPacket() {
	int found_packet = 0;
	AVPacket *next_packet;
	next_packet = new AVPacket();
	found_packet = av_read_frame(pFormatCtx, next_packet);

	if (packet) {
		// Remove previous packet before getting next one
		RemoveAVPacket(packet);
		packet = NULL;
	}
	if (found_packet >= 0) {
		// Update current packet pointer
		packet = next_packet;

		// Keep track of packet stats
		if (packet->stream_index == videoStream) {
			packet_status.video_read++;
		} else if (packet->stream_index == audioStream) {
			packet_status.audio_read++;
		}
	} else {
		// No more packets found
		delete next_packet;
		packet = NULL;
	}
	// Return if packet was found (or error number)
	return found_packet;
}

// Get an AVFrame (if any)
bool FFmpegReader::GetAVFrame() {
	int frameFinished = 0;
	// NVDEC failing on a stream it has already decoded (cuvidMapVideoFrame, the download's
	// cuMemcpy2DAsync: AVERROR_EXTERNAL) is a faulted GPU, not a bad packet. Skipping the frame,
	// as for a decode error, rendered black frames on 2026-11-20; it fails the export instead,
	// once this function has freed what it allocated.
	std::string hw_device_failure;
	auto note_hw_device_failure = [&](int err, const char* stage) {
#if USE_HW_ACCEL
		if (err == AVERROR_EXTERNAL && hw_de_on && hw_de_supported && !force_sw_decode && hw_decode_succeeded &&
			hw_device_failure.empty())
			hw_device_failure = std::string("hardware decode failed during ") + stage + ": " + av_err2string(err);
#else
		(void) err;
		(void) stage;
#endif
	};
	auto note_hw_decode_failure = [&](int err, const char* stage) {
#if USE_HW_ACCEL
		if (!hw_de_on || !hw_de_supported || force_sw_decode) {
			return;
		}
		if (err == AVERROR_INVALIDDATA && packet_status.video_decoded == 0) {
			hw_decode_error_count++;
			ZmqLogger::Instance()->AppendDebugMethod(
				std::string("FFmpegReader::GetAVFrame (hardware decode failure candidate during ") + stage + ")",
				"error_count", hw_decode_error_count,
				"error", err);
			if (hw_decode_error_count >= 3) {
				hw_decode_failed = true;
			}
		}
#else
		(void) err;
		(void) stage;
#endif
	};

	// Decode video frame
	AVFrame *next_frame = AV_ALLOCATE_FRAME();

#if IS_FFMPEG_3_2
	int send_packet_err = 0;
	int64_t send_packet_pts = 0;
	if ((packet && packet->stream_index == videoStream) || !packet) {
		send_packet_err = avcodec_send_packet(pCodecCtx, packet);

		if (packet && send_packet_err >= 0) {
			send_packet_pts = GetPacketPTS();
			hold_packet = false;
			ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::GetAVFrame (send packet succeeded)", "send_packet_err", send_packet_err, "send_packet_pts", send_packet_pts);
		}
	}

	#if USE_HW_ACCEL
		// What get_hw_dec_format chose: FFmpeg stores the callback's answer in the codec context.
		// It used to come back through globals (thread-local since 2026-10-01), which were empty
		// on any thread other than the one that decoded the first packet: a reader decoded by the
		// read-ahead worker and the caller in turn passed its CUDA frames on undownloaded
		// (decoded_on_device > 0 with GPU_DECODE off; review verification NEW-1).
		hw_de_av_pix_fmt = pCodecCtx->pix_fmt;
	#endif // USE_HW_ACCEL
		if (send_packet_err < 0 && send_packet_err != AVERROR_EOF) {
			ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::GetAVFrame (send packet: Not sent [" + av_err2string(send_packet_err) + "])", "send_packet_err", send_packet_err, "send_packet_pts", send_packet_pts);
			note_hw_decode_failure(send_packet_err, "send_packet");
			if (send_packet_err == AVERROR(EAGAIN)) {
				hold_packet = true;
				ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::GetAVFrame (send packet: AVERROR(EAGAIN): user must read output with avcodec_receive_frame()", "send_packet_pts", send_packet_pts);
			}
			if (send_packet_err == AVERROR(EINVAL)) {
				ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::GetAVFrame (send packet: AVERROR(EINVAL): codec not opened, it is an encoder, or requires flush", "send_packet_pts", send_packet_pts);
			}
			if (send_packet_err == AVERROR(ENOMEM)) {
				ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::GetAVFrame (send packet: AVERROR(ENOMEM): failed to add packet to internal queue, or legitimate decoding errors", "send_packet_pts", send_packet_pts);
			}
		}

		// Always try and receive a packet, if not EOF.
		// Even if the above avcodec_send_packet failed to send,
		// we might still need to receive a packet.
		int receive_frame_err = 0;
		AVFrame *decoded_frame = next_frame;
		AVFrame *next_frame2;
#if USE_HW_ACCEL
		if (hw_de_on && hw_de_supported) {
			next_frame2 = AV_ALLOCATE_FRAME();
		}
		else
#endif // USE_HW_ACCEL
		{
			next_frame2 = next_frame;
		}
		pFrame = AV_ALLOCATE_FRAME();
		while (receive_frame_err >= 0) {
			receive_frame_err = avcodec_receive_frame(pCodecCtx, next_frame2);

			if (receive_frame_err != 0) {
				ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::GetAVFrame (receive frame: frame not ready yet from decoder [\" + av_err2string(receive_frame_err) + \"])", "receive_frame_err", receive_frame_err, "send_packet_pts", send_packet_pts);
				note_hw_decode_failure(receive_frame_err, "receive_frame");
				note_hw_device_failure(receive_frame_err, "receive_frame");

				if (receive_frame_err == AVERROR_EOF) {
					ZmqLogger::Instance()->AppendDebugMethod(
							"FFmpegReader::GetAVFrame (receive frame: AVERROR_EOF: EOF detected from decoder, flushing buffers)", "send_packet_pts", send_packet_pts);
					avcodec_flush_buffers(pCodecCtx);
					packet_status.video_eof = true;
				}
				if (receive_frame_err == AVERROR(EINVAL)) {
					ZmqLogger::Instance()->AppendDebugMethod(
							"FFmpegReader::GetAVFrame (receive frame: AVERROR(EINVAL): invalid frame received, flushing buffers)", "send_packet_pts", send_packet_pts);
					avcodec_flush_buffers(pCodecCtx);
				}
				if (receive_frame_err == AVERROR(EAGAIN)) {
					ZmqLogger::Instance()->AppendDebugMethod(
							"FFmpegReader::GetAVFrame (receive frame: AVERROR(EAGAIN): output is not available in this state - user must try to send new input)", "send_packet_pts", send_packet_pts);
				}
				if (receive_frame_err == AVERROR_INPUT_CHANGED) {
					ZmqLogger::Instance()->AppendDebugMethod(
							"FFmpegReader::GetAVFrame (receive frame: AVERROR_INPUT_CHANGED: current decoded frame has changed parameters with respect to first decoded frame)", "send_packet_pts", send_packet_pts);
				}

				// Break out of decoding loop
				// Nothing ready for decoding yet
				break;
			}

#if USE_HW_ACCEL
			if (hw_de_on && hw_de_supported) {
				int err;
				// NV12 in the interop's CUDA context stays where NVDEC put it: ProcessVideoPacket
				// converts it on the GPU, and downloads it there only if that declines. Anything
				// else -- 10-bit, 4:4:4, an ordinary device -- is downloaded here as before.
				bool keep_on_device = false;
#if OPENSHOT_NVDEC_ON_DEVICE
				if (hw_frames_on_device && next_frame2->format == AV_PIX_FMT_CUDA &&
					next_frame2->hw_frames_ctx) {
					const auto *frames = reinterpret_cast<const AVHWFramesContext *>(
						next_frame2->hw_frames_ctx->data);
					keep_on_device = frames->sw_format == AV_PIX_FMT_NV12;
				}
#endif
				if (keep_on_device) {
					decoded_frame = next_frame2;
				} else if (next_frame2->hw_frames_ctx) {
					// A hardware frame (its format is the device's, hw_de_av_pix_fmt): bring it down.
					if ((err = av_hwframe_transfer_data(next_frame, next_frame2, 0)) < 0) {
						note_hw_device_failure(err, "hwframe_transfer");
						ZmqLogger::Instance()->AppendDebugMethod(
							"FFmpegReader::GetAVFrame (Failed to transfer data to output frame)",
							"hw_de_on", hw_de_on,
							"error", err);
						note_hw_decode_failure(AVERROR_INVALIDDATA, "hwframe_transfer");
						break;
					}
					if ((err = av_frame_copy_props(next_frame, next_frame2)) < 0) {
						ZmqLogger::Instance()->AppendDebugMethod(
							"FFmpegReader::GetAVFrame (Failed to copy props to output frame)",
							"hw_de_on", hw_de_on,
							"error", err);
						note_hw_decode_failure(AVERROR_INVALIDDATA, "hwframe_copy_props");
						break;
					}
					if (next_frame->format == AV_PIX_FMT_NONE) {
						next_frame->format = pCodecCtx->sw_pix_fmt;
					}
					if (next_frame->width <= 0) {
						next_frame->width = next_frame2->width;
					}
					if (next_frame->height <= 0) {
						next_frame->height = next_frame2->height;
					}
					decoded_frame = next_frame;
				} else {
					// Some hardware decoders can still return software-readable frames.
					decoded_frame = next_frame2;
				}
			}
			else
#endif // USE_HW_ACCEL
			{	// No hardware acceleration used -> no copy from GPU memory needed
				decoded_frame = next_frame2;
			}

			if (!decoded_frame->data[0]) {
				ZmqLogger::Instance()->AppendDebugMethod(
					"FFmpegReader::GetAVFrame (Decoded frame missing image data)",
					"format", decoded_frame->format,
					"width", decoded_frame->width,
					"height", decoded_frame->height);
				note_hw_decode_failure(AVERROR_INVALIDDATA, "decoded_frame_empty");
				break;
			}

			// TODO also handle possible further frames
			// Use only the first frame like avcodec_decode_video2
			frameFinished = 1;
			hw_decode_error_count = 0;
#if USE_HW_ACCEL
			if (hw_de_on && hw_de_supported && !force_sw_decode) {
				hw_decode_succeeded = true;
			}
#endif
			packet_status.video_decoded++;

			// Allocate image (align 32 for simd)
			AVPixelFormat decoded_pix_fmt = (AVPixelFormat)(decoded_frame->format);
			if (decoded_pix_fmt == AV_PIX_FMT_NONE)
				decoded_pix_fmt = (AVPixelFormat)(pStream->codecpar->format);
			const int decoded_width = decoded_frame->width > 0 ? decoded_frame->width : info.width;
			const int decoded_height = decoded_frame->height > 0 ? decoded_frame->height : info.height;
			// Take a reference to the decoder's buffer rather than allocating a second one and
			// copying into it. Decoded frames are refcounted, so the decoder simply gets a fresh
			// buffer for the next frame and this one lives until RemoveAVFrame drops the
			// reference -- which is what the copy was protecting against. It was 252 ms of a
			// 2426 ms source_4k run at 4K, and 40 ms at 1080p.
			av_frame_unref(pFrame);
			if (av_frame_ref(pFrame, decoded_frame) < 0) {
				throw OutOfMemory("Failed to reference decoded frame buffer", path);
			}
			pFrame->format = decoded_pix_fmt;
			pFrame->width = decoded_width;
			pFrame->height = decoded_height;
			pFrame->color_range = decoded_frame->color_range;
			pFrame->colorspace = decoded_frame->colorspace;
			pFrame->color_primaries = decoded_frame->color_primaries;
			pFrame->color_trc = decoded_frame->color_trc;
			pFrame->chroma_location = decoded_frame->chroma_location;

			// Get display PTS from video frame, often different than packet->pts.
			// Sending packets to the decoder (i.e. packet->pts) is async,
			// and retrieving packets from the decoder (frame->pts) is async. In most decoders
			// sending and retrieving are separated by multiple calls to this method.
			if (decoded_frame->pts != AV_NOPTS_VALUE) {
				// This is the current decoded frame (and should be the pts used) for
				// processing this data
				video_pts = decoded_frame->pts;
			} else if (decoded_frame->pkt_dts != AV_NOPTS_VALUE) {
				// Some videos only set this timestamp (fallback)
				video_pts = decoded_frame->pkt_dts;
			}

			ZmqLogger::Instance()->AppendDebugMethod(
					"FFmpegReader::GetAVFrame (Successful frame received)", "video_pts", video_pts, "send_packet_pts", send_packet_pts);

			// break out of loop after each successful image returned
			break;
		}
#if USE_HW_ACCEL
		if (hw_de_on && hw_de_supported && next_frame2 != next_frame) {
			AV_FREE_FRAME(&next_frame2);
		}
	#endif // USE_HW_ACCEL
#else
		avcodec_decode_video2(pCodecCtx, next_frame, &frameFinished, packet);

		// always allocate pFrame (because we do that in the ffmpeg >= 3.2 as well); it will always be freed later
		pFrame = AV_ALLOCATE_FRAME();

		// is frame finished
		if (frameFinished) {
			// AVFrames are clobbered on the each call to avcodec_decode_video, so we
			// must make a copy of the image data before this method is called again.
			avpicture_alloc((AVPicture *) pFrame, pCodecCtx->pix_fmt, info.width, info.height);
			av_picture_copy((AVPicture *) pFrame, (AVPicture *) next_frame, pCodecCtx->pix_fmt, info.width,
							info.height);
		}
#endif // IS_FFMPEG_3_2

	// deallocate the frame
	AV_FREE_FRAME(&next_frame);

	if (!hw_device_failure.empty())
		throw ErrorDecodingVideo(hw_device_failure + ": " + path, packet_status.video_decoded);

	// Did we get a video frame?
	return frameFinished;
}

bool FFmpegReader::ReopenWithoutHardwareDecode(int64_t requested_frame) {
#if USE_HW_ACCEL
	if (!hw_decode_failed || force_sw_decode) {
		return false;
	}

	ZmqLogger::Instance()->AppendDebugMethod(
		"FFmpegReader::ReopenWithoutHardwareDecode (falling back to software decode)",
		"requested_frame", requested_frame,
		"video_packets_read", packet_status.video_read,
		"video_packets_decoded", packet_status.video_decoded,
		"hw_decode_error_count", hw_decode_error_count);

	openshot::GpuCounters::Add(openshot::GpuCounters::HardwareDecodeFallback);
	force_sw_decode = true;
	hw_decode_failed = false;
	hw_decode_error_count = 0;

	Close();
	Open();
	Seek(requested_frame);
	return true;
#else
	(void) requested_frame;
	return false;
#endif
}

bool FFmpegReader::HardwareDecodeSuccessful() const {
#if USE_HW_ACCEL
	return hw_decode_succeeded;
#else
	return false;
#endif
}

// Check the current seek position and determine if we need to seek again
bool FFmpegReader::CheckSeek(bool is_video) {
	// Are we seeking for a specific frame?
	if (is_seeking) {
		// Determine if both an audio and video packet have been decoded since the seek happened.
		// If not, allow the ReadStream method to keep looping
		if ((is_video_seek && !seek_video_frame_found) || (!is_video_seek && !seek_audio_frame_found))
			return false;

		// Check for both streams
		if ((info.has_video && !seek_video_frame_found) || (info.has_audio && !seek_audio_frame_found))
			return false;

		// Determine max seeked frame
		int64_t max_seeked_frame = std::max(seek_audio_frame_found, seek_video_frame_found);

		// determine if we are "before" the requested frame
		if (max_seeked_frame >= seeking_frame) {
			// SEEKED TOO FAR
			ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::CheckSeek (Too far, seek again)",
											"is_video_seek", is_video_seek,
											"max_seeked_frame", max_seeked_frame,
											"seeking_frame", seeking_frame,
											"seeking_pts", seeking_pts,
											"seek_video_frame_found", seek_video_frame_found,
											"seek_audio_frame_found", seek_audio_frame_found);

			// Seek again... to the nearest Keyframe
			Seek(seeking_frame - (10 * seek_count * seek_count));
		} else {
			// SEEK WORKED
			ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::CheckSeek (Successful)",
											"is_video_seek", is_video_seek,
											"packet->pts", GetPacketPTS(),
											"seeking_pts", seeking_pts,
											"seeking_frame", seeking_frame,
											"seek_video_frame_found", seek_video_frame_found,
											"seek_audio_frame_found", seek_audio_frame_found);

			// Seek worked, and we are "before" the requested frame
			is_seeking = false;
			seeking_frame = 0;
			seeking_pts = -1;
		}
	}

	// return the pts to seek to (if any)
	return is_seeking;
}

// Process a video packet
// NVDEC's frame -> an RGBA GPU frame, without leaving the device (W23).
//
// copyNV12 puts the two planes into this reader's interop images, GpuYuv samples them, and the
// submit waits on the copy. Null means "download it instead": no interop, the device went away,
// or anything failed.
namespace {

// The CUDA<->Vulkan handshake gave up (CudaInterop::Lost: a sticky CUDA error, or a wait that ran
// out): the frame cannot be produced, on the GPU or by downloading it, so the export fails instead
// of waiting for ever (prod, 2026-11-20).
void throwIfGpuLost(const std::string& path)
{
	if (openshot::CudaInterop::Lost())
		throw openshot::ErrorDecodingVideo("the GPU stopped answering (" + openshot::CudaInterop::LostReason() + "): " + path);
}

}   // namespace

std::shared_ptr<openshot::GpuFrame> FFmpegReader::ConvertOnDevice(int out_width, int out_height) {
#if OPENSHOT_NVDEC_ON_DEVICE
	openshot::CudaInterop &interop = openshot::CudaInterop::Instance();
	if (!pFrame || pFrame->format != AV_PIX_FMT_CUDA || !openshot::GpuDevice::Instance().available() ||
		!interop.available())
		return nullptr;

	const int width = pFrame->width;
	const int height = pFrame->height;
	if (!device_luma || !device_chroma || !device_luma->valid() || !device_chroma->valid() ||
		device_luma->width() != width || device_luma->height() != height) {
		device_luma = interop.createImage(width, height, openshot::GpuImage::Format::R8);
		device_chroma = interop.createImage((width + 1) / 2, (height + 1) / 2,
											openshot::GpuImage::Format::R8G8);
		if (!device_luma || !device_chroma)
			return nullptr;
	}

	// Each copy must be waited on by exactly the next submit that names its semaphore, and a
	// submit takes everything this thread's recorder holds, so copy, draw, submit and re-arm
	// happen as one step whichever reader, on whichever thread, gets here first. Close() takes
	// the same lock to destroy a hardware decoder.
	std::shared_ptr<openshot::GpuFrame> converted;
	bool submitted = false;
	bool inserted = false;
	{
		const std::lock_guard<std::mutex> lock(gConvertSequence);
		if (!interop.copyNV12(pFrame, *device_luma, *device_chroma, decode_stream)) {
			// It can fail after queuing part of its work (the semaphore wait, a plane's copy):
			// drain it before the caller downloads and frees pFrame, and take new images, since
			// whether their semaphores were consumed or signalled is no longer known.
			interop.synchronizeStream(decode_stream ? decode_stream : interop.cudaStream());
			device_luma.reset();
			device_chroma.reset();
			throwIfGpuLost(path);
			return nullptr;
		}

		converted = openshot::GpuYuv::Convert(
			*device_luma, *device_chroma,
			openshot::GpuYuv::MatrixOf((int) pFrame->colorspace, width, height),
			pFrame->color_range == AVCOL_RANGE_JPEG, out_width, out_height);

		// Submitted even if the conversion declined: the copy has signalled, and only a submit
		// that waits on it clears the semaphore for the next frame.
		const unsigned long long copied = interop.waitSemaphore(*device_luma);
		submitted = openshot::GpuDevice::Instance().submit(false, &copied, 1, nullptr, 0, nullptr, &inserted);
		// The conversion above is the only thing that samples these images -- the compositor
		// gets the RGBA frame it drew -- so this is the submit prepareForCopy() has to follow.
		// Re-arming them now takes the Vulkan-to-CUDA handshake off the next frame's critical
		// path.
		if (submitted)
			interop.prepareForCopy(*device_luma, *device_chroma);
	}
	// The caller frees pFrame -- which unmaps the decoder's surface -- as soon as this returns,
	// so the copy out of it must have run by then (CudaInterop::waitForNV12Copy), failed submit
	// or not. Outside the sequence lock (review P1, 2026-10-01): the copy and its event are this
	// reader's own, and holding the process-wide lock across a host wait made every NVDEC reader
	// of every export take turns through it.
	//
	// A false return means the event could not be recorded or waited on: then drain the whole
	// stream, which is this reader's own (review C6, 2026-10-01: the result used to be ignored).
	if (!interop.waitForNV12Copy(*device_luma))
		interop.synchronizeStream(decode_stream ? decode_stream : interop.cudaStream());
	throwIfGpuLost(path);
	if (!submitted) {
		// Inserted but not submitted: the recording that waits on the copy's semaphore is queued
		// and the next submit (anyone's) sends it, which consumes the signal -- the images stay.
		// Not inserted: the semaphore is signalled and nothing will ever wait on it, so the next
		// copy into these images would signal it a second time (review C8). New images, new
		// semaphores; the copy event above was recorded after the signal, so nothing is pending
		// on them any more.
		if (!inserted) {
			device_luma.reset();
			device_chroma.reset();
		}
		return nullptr;
	}
	if (converted)
		openshot::GpuCounters::Add(openshot::GpuCounters::DecodedOnDevice);
	return converted;
#else
	(void) out_width;
	(void) out_height;
	return nullptr;
#endif
}

void FFmpegReader::ProcessVideoPacket(int64_t requested_frame) {
    // 1. Decode next frame (sets video_pts)
    int frame_finished = GetAVFrame();
    if (!frame_finished) {
        if (pFrame) { RemoveAVFrame(pFrame); }
        return;
    }

    // 2. Compute current frame number from PTS
    int64_t current_frame = ConvertVideoPTStoFrame(video_pts);

    if (!seek_video_frame_found && is_seeking)
        seek_video_frame_found = current_frame;

    // Ensure the requested frame exists in working cache
    working_cache.Add(CreateFrame(requested_frame));

    ZmqLogger::Instance()->AppendDebugMethod(
        "FFmpegReader::ProcessVideoPacket (Before)",
        "requested_frame", (float)requested_frame,
        "current_frame",   (float)current_frame
    );

    // 3. Sizes / formats
    // The source format is the one pFrame actually holds, NOT pCodecCtx->pix_fmt. With hardware
    // decode on, the codec context's format is the hardware one (AV_PIX_FMT_CUDA for NVDEC) while
    // pFrame is the frame that came back from av_hwframe_transfer_data, in a software format
    // (NV12). Handing swscale the hardware format makes sws_getCachedContext return null --
    // "cuda is not supported as input pixel format" -- and the reader threw OutOfMemory on the
    // first frame. That was the whole of the hardware-decode breakage; see GPU-WORKLIST W23.
    PixelFormat src_pix_fmt = (PixelFormat) pFrame->format;
    if (src_pix_fmt == AV_PIX_FMT_NONE)
        src_pix_fmt = pCodecCtx->pix_fmt;
    const int src_w = info.width;
    const int src_h = info.height;

    // Decide output size
    int output_width  = src_w;
    int output_height = src_h;

    // Your intended behavior: only downscale when ENABLE_LEGACY_MODE==true
    const bool should_scale = true; // openshot::Settings::Instance()->ENABLE_LEGACY_MODE;
    if (should_scale) {
        int max_w = src_w;
        int max_h = src_h;

        Clip *parent = static_cast<Clip *>(ParentClip());
        if (parent) {
            if (parent->ParentTimeline()) {
                max_w = parent->ParentTimeline()->preview_width;
                max_h = parent->ParentTimeline()->preview_height;
            }

            if (parent->scale == SCALE_FIT || parent->scale == SCALE_STRETCH) {
                const float sx = parent->scale_x.GetMaxPoint().co.Y;
                const float sy = parent->scale_y.GetMaxPoint().co.Y;
                max_w = std::max<float>(max_w, max_w * sx);
                max_h = std::max<float>(max_h, max_h * sy);

            } else if (parent->scale == SCALE_CROP) {
                const float sx = parent->scale_x.GetMaxPoint().co.Y;
                const float sy = parent->scale_y.GetMaxPoint().co.Y;
                QSize width_size ( max_w * sx,  std::round(max_w  / (float(src_w) / float(src_h))) );
                QSize height_size( std::round(max_h / (float(src_h) / float(src_w))), max_h * sy );
                if (width_size.width() >= max_w && width_size.height() >= max_h) {
                    max_w = std::max(max_w, width_size.width());
                    max_h = std::max(max_h, width_size.height());
                } else {
                    max_w = std::max(max_w, height_size.width());
                    max_h = std::max(max_h, height_size.height());
                }

            } else {
            	// Don't use scale_x/scale_y for prescaling decision
            	if (parent->ParentTimeline()) {
            		max_w = parent->ParentTimeline()->preview_width;
            		max_h = parent->ParentTimeline()->preview_height;
            	}
            }
        }

        // Downscale only if both dims can shrink, keep AR
        if (max_w > 0 && max_h > 0 && max_w < src_w && max_h < src_h) {
            const float ratio = float(src_w) / float(src_h);
            const int possible_w = std::round(max_h * ratio);
            const int possible_h = std::round(max_w / ratio);
            if (possible_w <= max_w) {
                output_width  = possible_w;
                output_height = max_h;
            } else {
                output_width  = max_w;
                output_height = possible_h;
            }
        }
    } // else: keep original size (no downscale)

    // 4. Compensate non-square pixels (SAR)
    if (info.pixel_ratio.num != info.pixel_ratio.den) {
        // Expand/shrink width so storage AR becomes 1:1 display AR
        output_width = std::max(
            1,
            int(std::round(output_width * double(info.pixel_ratio.num) / info.pixel_ratio.den))
        );
    }

    // 5. The GPU converts and pre-scales in one pass when there is one.
    //
    // This is the point of the whole GPU path: the frame is born on the GPU and stays there for
    // the compositor, so the only thing that crosses the bus is the YUV (1.5 bytes a pixel against
    // 4 for the RGBA that would come back), and sws_scale -- 95 % of this reader's wall clock --
    // does not run at all. Null means "no GPU, or a layout this does not handle", and the swscale
    // path below is unchanged.
    std::shared_ptr<Frame> f = CreateFrame(current_frame);
    std::shared_ptr<openshot::GpuFrame> gpu_converted;
#if USE_HW_ACCEL
    // NVDEC's frame, still on the device (GetAVFrame kept it there). Converted where it is, or
    // brought down to the host and handed to the ordinary path below if that declines.
    if (src_pix_fmt == AV_PIX_FMT_CUDA) {
        gpu_converted = ConvertOnDevice(output_width, output_height);
        if (!gpu_converted) {
            AVFrame *host = AV_ALLOCATE_FRAME();
            if (!host || av_hwframe_transfer_data(host, pFrame, 0) < 0 ||
                av_frame_copy_props(host, pFrame) < 0) {
                AV_FREE_FRAME(&host);
                throw OutOfMemory("Failed to download a hardware-decoded frame", path);
            }
            av_frame_unref(pFrame);
            av_frame_move_ref(pFrame, host);
            AV_FREE_FRAME(&host);
            src_pix_fmt = (PixelFormat) pFrame->format;
        }
    }
#endif
    if (!gpu_converted && openshot::Settings::Instance()->GPU_DECODE &&
        openshot::GpuDevice::Instance().available() &&
        openshot::GpuYuv::Supports((int) src_pix_fmt)) {
        openshot::GpuYuvPlane gpu_planes[3];
        const int plane_count =
            openshot::GpuYuv::LayoutOf((int) src_pix_fmt) == openshot::GpuYuv::Layout::NV12 ? 2 : 3;
        const bool chroma_half_height = true;   // every layout here is 4:2:0
        for (int plane = 0; plane < plane_count; ++plane) {
            gpu_planes[plane].data = pFrame->data[plane];
            gpu_planes[plane].stride = pFrame->linesize[plane];
            const bool is_luma = plane == 0;
            gpu_planes[plane].width = is_luma ? src_w : (src_w + 1) / 2;
            gpu_planes[plane].height =
                is_luma || !chroma_half_height ? src_h : (src_h + 1) / 2;
        }
        gpu_converted = openshot::GpuYuv::Convert(
            openshot::GpuYuv::LayoutOf((int) src_pix_fmt),
            openshot::GpuYuv::MatrixOf((int) pFrame->colorspace, src_w, src_h),
            openshot::GpuYuv::IsFullRange((int) src_pix_fmt) ||
                pFrame->color_range == AVCOL_RANGE_JPEG,
            gpu_planes, plane_count, output_width, output_height);
    }

    if (gpu_converted) {
        if (src_pix_fmt != AV_PIX_FMT_CUDA)
            openshot::GpuCounters::Add(openshot::GpuCounters::DecodedOnGpu);
        f->AttachGpuFrame(gpu_converted);
        working_cache.Add(f);
        last_video_frame = f;
        RemoveAVFrame(pFrame);

        video_pts_seconds = (double(video_pts) * info.video_timebase.ToDouble()) + pts_offset_seconds;
        ZmqLogger::Instance()->AppendDebugMethod(
            "FFmpegReader::ProcessVideoPacket (After, on the GPU)",
            "requested_frame", (float)requested_frame,
            "current_frame",   (float)current_frame,
            "f->number",       (float)f->number
        );
        return;
    }

    // 5b. Allocate aligned RGBA buffer and cached RGB frame
    const int bytes_per_pixel = 4;

    // The Frame gets a tight bytes-per-line (no hidden alignment that can truncate the effective
    // width): effects index its pixels as one width * height run.
    const int bytes_per_line = output_width * bytes_per_pixel;

    // swscale converts into a stride a whole number of 8-pixel blocks wide. Its x86 yuv->rgb
    // converters (yuv420p, yuvj420p, yuva420p unscaled to RGBA; FFmpeg 6.1) work in 8-pixel
    // blocks: they round the row up to 8 and, when that rounded row does not fit the destination
    // stride, do one block fewer, so the last width % 8 pixels of every row are never written
    // (measured: every width with width % 16 of 2, 4 or 6). With a tight stride and a pooled
    // buffer those columns kept whatever an earlier frame left there: a 1-4 px line of garbage
    // down the right edge of such a clip, most visible on a
    // WebM overlay whose edge should be transparent (export 6b119d5eccf31208ba305111, a 1236 px
    // wide VP9 with alpha, 2026-12-03). The rows are packed back to the tight stride after the
    // conversion; widths that are a multiple of 8 (nearly every video) skip that.
    const int sws_bytes_per_line = ((output_width + 7) & ~7) * bytes_per_pixel;
    const int buf_size = sws_bytes_per_line * output_height;

    // sws_scale may use SIMD (SSE/AVX) internally, writing in 16/32-byte chunks.
    // When linesize is not a multiple of the SIMD width, the last store on the
    // final row can overshoot the buffer.  Add 128 bytes of padding to absorb this.
    constexpr int SWS_SIMD_PADDING = 128;
    constexpr size_t ALIGN = 32;
    const int aligned_size = ((buf_size + SWS_SIMD_PADDING + int(ALIGN) - 1) / int(ALIGN)) * int(ALIGN);

    // From the pool, not from malloc: see FrameBufferPool above for what allocating this fresh
    // every frame was costing.
    uint8_t *buffer = FrameBufferPool::Instance().acquire(aligned_size);
    if (!buffer) throw OutOfMemory("Failed to allocate image buffer", path);

    // Defensive: avoid visible garbage if anything is left unwritten
    // No memset here. sws_scale writes every pixel of the destination (into the 8-pixel stride
    // above; into a tight one it does not, see there), so zeroing it first is a
    // second full-frame pass over the same memory for nothing -- 153 ms of a 1279 ms single_video
    // run at 1080p, more than sws_scale itself cost there. The SWS_SIMD_PADDING above is what
    // absorbs the SIMD overshoot; it is deliberately never read.

    AVFrame *pFrameRGB = pFrameRGB_cached;
    if (!pFrameRGB) {
        pFrameRGB = AV_ALLOCATE_FRAME();
        if (!pFrameRGB) throw OutOfMemory("Failed to allocate frame buffer", path);
        pFrameRGB_cached = pFrameRGB;
    }
    AV_RESET_FRAME(pFrameRGB);

    pFrameRGB->format = PIX_FMT_RGBA;
    pFrameRGB->width  = output_width;
    pFrameRGB->height = output_height;
    av_image_fill_arrays(pFrameRGB->data, pFrameRGB->linesize, buffer, (AVPixelFormat) AV_PIX_FMT_RGBA, output_width, output_height, 1);
    pFrameRGB->linesize[0] = sws_bytes_per_line;

    // 6. Reuse sws context; convert to RGBA
    int sws_flags = openshot::Settings::Instance()->HIGH_QUALITY_SCALING ? SWS_BICUBIC : SWS_FAST_BILINEAR;

    // swscale slice threading was tried here and does nothing: with the decoder thread count held
    // fixed, source_4k measured 663.8 / 674.0 / 650.0 / 682.9 ms of sws_scale at 1, 2, 4 and 8
    // threads -- flat within noise. The conversion is memory-bandwidth bound, not compute bound,
    // so the cached helper is kept and W08's "thread swscale" sub-task is closed on measurement.
    img_convert_ctx = sws_getCachedContext(
        img_convert_ctx,
        src_w, src_h, src_pix_fmt,
        output_width, output_height, PIX_FMT_RGBA,
        sws_flags, nullptr, nullptr, nullptr
    );
    if (!img_convert_ctx)
        throw OutOfMemory("Failed to initialize sws context", path);

    // Decode with the matrix and range the stream declares (2026-09-23), as the GPU conversion
    // already did. swscale otherwise assumes BT.601 limited whatever the file says, which put a
    // colour shift on every BT.709-tagged input -- invisible only while the writer made the
    // opposite mistake. Undeclared streams keep BT.601, so untagged media decodes as it did.
    {
        const int space = pFrame->colorspace;
        const int sws_space = space == AVCOL_SPC_BT709 ? SWS_CS_ITU709
                            : (space == AVCOL_SPC_BT2020_NCL || space == AVCOL_SPC_BT2020_CL) ? SWS_CS_BT2020
                            : SWS_CS_DEFAULT;
        const int full_range = pFrame->color_range == AVCOL_RANGE_JPEG ||
                               src_pix_fmt == AV_PIX_FMT_YUVJ420P || src_pix_fmt == AV_PIX_FMT_YUVJ422P ||
                               src_pix_fmt == AV_PIX_FMT_YUVJ444P;
        const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get((AVPixelFormat) src_pix_fmt);
        const bool is_rgb = desc && (desc->flags & AV_PIX_FMT_FLAG_RGB);
        if (sws_space != SWS_CS_DEFAULT && !is_rgb) {
            sws_setColorspaceDetails(img_convert_ctx, sws_getCoefficients(sws_space), full_range,
                                     sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);
        }
    }

    openshot::GpuCounters::Add(openshot::GpuCounters::DecodedOnCpu);
    sws_scale(img_convert_ctx, pFrame->data, pFrame->linesize, 0, src_h,
              pFrameRGB->data, pFrameRGB->linesize);
    // Pack the rows to the Frame's tight stride, in place: every row moves towards the start of
    // the buffer, so none lands on a row not yet moved.
    if (sws_bytes_per_line != bytes_per_line) {
        for (int y = 1; y < output_height; ++y)
            std::memmove(buffer + std::size_t(y) * bytes_per_line,
                         buffer + std::size_t(y) * sws_bytes_per_line, bytes_per_line);
    }

    // 7. Wrap in Frame and cache
    //
    // The QImage is built here rather than through AddImage(raw), because that overload hard-codes
    // openshot::cleanUpBuffer as the cleanup and this buffer has to go back to the pool instead.
    auto wrapped = std::make_shared<QImage>(
        buffer, output_width, output_height, bytes_per_line,
        info.has_alpha ? QImage::Format_RGBA8888 : QImage::Format_RGBA8888_Premultiplied,
        (QImageCleanupFunction) &FrameBufferPool::Release, (void*) buffer);
    f->AddImage(wrapped);
    working_cache.Add(f);
    last_video_frame = f;

    // 8. Cleanup packet, update PTS secs, debug
    RemoveAVFrame(pFrame); // keep caches alive

    video_pts_seconds = (double(video_pts) * info.video_timebase.ToDouble()) + pts_offset_seconds;

    ZmqLogger::Instance()->AppendDebugMethod(
        "FFmpegReader::ProcessVideoPacket (After)",
        "requested_frame",   (float)requested_frame,
        "current_frame",     (float)current_frame,
        "f->number",         (float)f->number,
        "video_pts_seconds", (float)video_pts_seconds
    );
}

// Process an audio packet
void FFmpegReader::ProcessAudioPacket(int64_t requested_frame) {
	AudioLocation location;
	// Calculate location of current audio packet
	if (packet && packet->pts != AV_NOPTS_VALUE) {
		// Determine related video frame and starting sample # from audio PTS
		location = GetAudioPTSLocation(packet->pts);

		// Track 1st audio packet after a successful seek
		if (!seek_audio_frame_found && is_seeking)
			seek_audio_frame_found = location.frame;
	}

	// Create or get the existing frame object. Requested frame needs to be created
	// in working_cache at least once. Seek can clear the working_cache, so we must
	// add the requested frame back to the working_cache here. If it already exists,
	// it will be moved to the top of the working_cache.
	working_cache.Add(CreateFrame(requested_frame));

	// Debug output
	ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::ProcessAudioPacket (Before)",
										  "requested_frame", requested_frame,
										  "target_frame", location.frame,
										  "starting_sample", location.sample_start);

	// Init an AVFrame to hold the decoded audio samples
	int frame_finished = 0;
	AVFrame *audio_frame = AV_ALLOCATE_FRAME();
	AV_RESET_FRAME(audio_frame);

	int packet_samples = 0;
	int data_size = 0;

#if IS_FFMPEG_3_2
		int send_packet_err =  avcodec_send_packet(aCodecCtx, packet);
		if (send_packet_err < 0 && send_packet_err != AVERROR_EOF) {
			ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::ProcessAudioPacket (Packet not sent)");
		}
		else {
			int receive_frame_err = avcodec_receive_frame(aCodecCtx, audio_frame);
			if (receive_frame_err >= 0) {
				frame_finished = 1;
			}
			if (receive_frame_err == AVERROR_EOF) {
				ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::ProcessAudioPacket (EOF detected from decoder)");
				packet_status.audio_eof = true;
			}
			if (receive_frame_err == AVERROR(EINVAL) || receive_frame_err == AVERROR_EOF) {
				ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::ProcessAudioPacket (invalid frame received or EOF from decoder)");
				avcodec_flush_buffers(aCodecCtx);
			}
			if (receive_frame_err != 0) {
				ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::ProcessAudioPacket (frame not ready yet from decoder)");
			}
		}
#else
		int used = avcodec_decode_audio4(aCodecCtx, audio_frame, &frame_finished, packet);
#endif

	if (frame_finished) {
		packet_status.audio_decoded++;

		// This can be different than the current packet, so we need to look
		// at the current AVFrame from the audio decoder. This timestamp should
		// be used for the remainder of this function
		audio_pts = audio_frame->pts;

		// Determine related video frame and starting sample # from audio PTS
		location = GetAudioPTSLocation(audio_pts);

		// determine how many samples were decoded
		int plane_size = -1;
#if HAVE_CH_LAYOUT
		int nb_channels = AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->ch_layout.nb_channels;
#else
		int nb_channels = AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->channels;
#endif
		data_size = av_samples_get_buffer_size(&plane_size, nb_channels,
											   audio_frame->nb_samples, (AVSampleFormat) (AV_GET_SAMPLE_FORMAT(aStream, aCodecCtx)), 1);

		// Calculate total number of samples
		packet_samples = audio_frame->nb_samples * nb_channels;
	} else {
		if (audio_frame) {
			// Free audio frame
			AV_FREE_FRAME(&audio_frame);
		}
	}

	// Estimate the # of samples and the end of this packet's location (to prevent GAPS for the next timestamp)
	int pts_remaining_samples = packet_samples / info.channels; // Adjust for zero based array

	// Bail if no samples found
	if (pts_remaining_samples == 0) {
		ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::ProcessAudioPacket (No samples, bailing)",
										   "packet_samples", packet_samples,
										   "info.channels", info.channels,
										   "pts_remaining_samples", pts_remaining_samples);
		return;
	}

	while (pts_remaining_samples) {
		// Get Samples per frame (for this frame number)
		int samples_per_frame = Frame::GetSamplesPerFrame(previous_packet_location.frame, info.fps, info.sample_rate, info.channels);

		// Calculate # of samples to add to this frame
		int samples = samples_per_frame - previous_packet_location.sample_start;
		if (samples > pts_remaining_samples)
			samples = pts_remaining_samples;

		// Decrement remaining samples
		pts_remaining_samples -= samples;

		if (pts_remaining_samples > 0) {
			// next frame
			previous_packet_location.frame++;
			previous_packet_location.sample_start = 0;
		} else {
			// Increment sample start
			previous_packet_location.sample_start += samples;
		}
	}

	ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::ProcessAudioPacket (ReSample)",
										  "packet_samples", packet_samples,
										  "info.channels", info.channels,
										  "info.sample_rate", info.sample_rate,
										  "aCodecCtx->sample_fmt", AV_GET_SAMPLE_FORMAT(aStream, aCodecCtx));

	// Create output frame
	AVFrame *audio_converted = AV_ALLOCATE_FRAME();
	AV_RESET_FRAME(audio_converted);
	audio_converted->nb_samples = audio_frame->nb_samples;
	av_samples_alloc(audio_converted->data, audio_converted->linesize, info.channels, audio_frame->nb_samples, AV_SAMPLE_FMT_FLTP, 0);

	SWRCONTEXT *avr = avr_ctx;
	// setup resample context if needed
	if (!avr) {
		avr = SWR_ALLOC();

		#if HAVE_CH_LAYOUT
	av_opt_set_chlayout(avr, "in_chlayout", &AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->ch_layout, 0);
	av_opt_set_chlayout(avr, "out_chlayout", &AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->ch_layout, 0);
#else
	av_opt_set_int(avr, "in_channel_layout", AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->channel_layout, 0);
	av_opt_set_int(avr, "out_channel_layout", AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->channel_layout, 0);
	av_opt_set_int(avr, "in_channels", info.channels, 0);
	av_opt_set_int(avr, "out_channels", info.channels, 0);
#endif
	av_opt_set_int(avr, "in_sample_fmt", AV_GET_SAMPLE_FORMAT(aStream, aCodecCtx), 0);
	av_opt_set_int(avr, "out_sample_fmt", AV_SAMPLE_FMT_FLTP, 0);
	av_opt_set_int(avr, "in_sample_rate", info.sample_rate, 0);
	av_opt_set_int(avr, "out_sample_rate", info.sample_rate, 0);
	SWR_INIT(avr);
	avr_ctx = avr;
	}

	// Convert audio samples
	int nb_samples = SWR_CONVERT(avr,	// audio resample context
							 audio_converted->data,		  // output data pointers
							 audio_converted->linesize[0],   // output plane size, in bytes. (0 if unknown)
							 audio_converted->nb_samples,	// maximum number of samples that the output buffer can hold
							 audio_frame->data,			  // input data pointers
							 audio_frame->linesize[0],	   // input plane size, in bytes (0 if unknown)
							 audio_frame->nb_samples);	   // number of input samples to convert

	int64_t starting_frame_number = -1;
	for (int channel_filter = 0; channel_filter < info.channels; channel_filter++) {
		// Array of floats (to hold samples for each channel)
		starting_frame_number = location.frame;
		int channel_buffer_size = nb_samples;
		auto *channel_buffer = (float *) (audio_converted->data[channel_filter]);

		// Loop through samples, and add them to the correct frames
		int start = location.sample_start;
		int remaining_samples = channel_buffer_size;
		while (remaining_samples > 0) {
			// Get Samples per frame (for this frame number)
			int samples_per_frame = Frame::GetSamplesPerFrame(starting_frame_number, info.fps, info.sample_rate, info.channels);

			// Calculate # of samples to add to this frame
			int samples = std::fmin(samples_per_frame - start, remaining_samples);

			// Create or get the existing frame object
			std::shared_ptr<Frame> f = CreateFrame(starting_frame_number);

			// Add samples for current channel to the frame.
			f->AddAudio(true, channel_filter, start, channel_buffer, samples, 1.0f);

			// Debug output
			ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::ProcessAudioPacket (f->AddAudio)",
											"frame", starting_frame_number,
											"start", start,
											"samples", samples,
											"channel", channel_filter,
											"samples_per_frame", samples_per_frame);

			// Add or update cache
			working_cache.Add(f);

			// Decrement remaining samples
			remaining_samples -= samples;

			// Increment buffer (to next set of samples)
			if (remaining_samples > 0)
				channel_buffer += samples;

			// Increment frame number
			starting_frame_number++;

			// Reset starting sample #
			start = 0;
		}
	}

	// Free AVFrames
	av_free(audio_converted->data[0]);
	AV_FREE_FRAME(&audio_converted);
	AV_FREE_FRAME(&audio_frame);

	// Get audio PTS in seconds
	audio_pts_seconds = (double(audio_pts) * info.audio_timebase.ToDouble()) + pts_offset_seconds;

	// Debug output
	ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::ProcessAudioPacket (After)",
										  "requested_frame", requested_frame,
										  "starting_frame", location.frame,
										  "end_frame", starting_frame_number - 1,
										  "audio_pts_seconds", audio_pts_seconds);

}


// Seek to a specific frame.  This is not always frame accurate, it's more of an estimation on many codecs.
void FFmpegReader::Seek(int64_t requested_frame) {
	// Adjust for a requested frame that is too small or too large
	if (requested_frame < 1)
		requested_frame = 1;
	if (requested_frame > info.video_length)
		requested_frame = info.video_length;
	if (requested_frame > largest_frame_processed && packet_status.end_of_file) {
		// Not possible to search past largest_frame once EOF is reached (no more packets)
		return;
	}

	// Debug output
	ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::Seek",
										  "requested_frame", requested_frame,
										  "seek_count", seek_count,
										  "last_frame", last_frame);

	// Clear working cache (since we are seeking to another location in the file)
	working_cache.Clear();

	// Reset the last frame variable
	video_pts = 0.0;
	video_pts_seconds = NO_PTS_OFFSET;
	audio_pts = 0.0;
	audio_pts_seconds = NO_PTS_OFFSET;
	hold_packet = false;
	last_frame = 0;
	current_video_frame = 0;
	largest_frame_processed = 0;
	bool has_audio_override = info.has_audio;
	bool has_video_override = info.has_video;

	// Init end-of-file detection variables
	packet_status.reset(false);

	// Increment seek count
	seek_count++;

	// If seeking near frame 1, we need to close and re-open the file (this is more reliable than seeking)
	int buffer_amount = std::max(OPEN_MP_NUM_PROCESSORS, 8);
	if (requested_frame - buffer_amount < 20) {
		// prevent Open() from seeking again
		is_seeking = true;

		// Close and re-open file (basically seeking to frame 1). Straight after Open() only the
		// demuxer has moved, so only the demuxer is reopened: a full Close()/Open() here destroyed
		// and created every hardware decoder a second time per clip, each under the process-wide
		// codec lock (review P2, 2026-10-01).
		const bool rewound = fresh_open && RewindFreshOpen();
		fresh_open = false;
		if (!rewound) {
			Close();
			Open();
		}

		// Update overrides (since closing and re-opening might update these)
		info.has_audio = has_audio_override;
		info.has_video = has_video_override;

		// Not actually seeking, so clear these flags
		is_seeking = false;
		if (seek_count == 1) {
			// Don't redefine this on multiple seek attempts for a specific frame
			seeking_frame = 1;
			seeking_pts = ConvertFrameToVideoPTS(1);
		}
		seek_audio_frame_found = 0; // used to detect which frames to throw away after a seek
		seek_video_frame_found = 0; // used to detect which frames to throw away after a seek

	} else {
		// Seek to nearest key-frame (aka, i-frame)
		bool seek_worked = false;
		int64_t seek_target = 0;

		// Seek video stream (if any), except album arts
		if (!seek_worked && info.has_video && !HasAlbumArt()) {
			seek_target = ConvertFrameToVideoPTS(requested_frame - buffer_amount);
			if (av_seek_frame(pFormatCtx, info.video_stream_index, seek_target, AVSEEK_FLAG_BACKWARD) < 0) {
				fprintf(stderr, "%s: error while seeking video stream\n", pFormatCtx->AV_FILENAME);
			} else {
				// VIDEO SEEK
				is_video_seek = true;
				seek_worked = true;
			}
		}

		// Seek audio stream (if not already seeked... and if an audio stream is found)
		if (!seek_worked && info.has_audio) {
			seek_target = ConvertFrameToAudioPTS(requested_frame - buffer_amount);
			if (av_seek_frame(pFormatCtx, info.audio_stream_index, seek_target, AVSEEK_FLAG_BACKWARD) < 0) {
				fprintf(stderr, "%s: error while seeking audio stream\n", pFormatCtx->AV_FILENAME);
			} else {
				// AUDIO SEEK
				is_video_seek = false;
				seek_worked = true;
			}
		}

		// Was the seek successful?
		if (seek_worked) {
			// Flush audio buffer
			if (info.has_audio)
				avcodec_flush_buffers(aCodecCtx);

			// Flush video buffer
			if (info.has_video)
				avcodec_flush_buffers(pCodecCtx);

			// Reset previous audio location to zero
			previous_packet_location.frame = -1;
			previous_packet_location.sample_start = 0;

			// init seek flags
			is_seeking = true;
			if (seek_count == 1) {
				// Don't redefine this on multiple seek attempts for a specific frame
				seeking_pts = seek_target;
				seeking_frame = requested_frame;
			}
			seek_audio_frame_found = 0; // used to detect which frames to throw away after a seek
			seek_video_frame_found = 0; // used to detect which frames to throw away after a seek

		} else {
			// seek failed
			seeking_pts = 0;
			seeking_frame = 0;

			// prevent Open() from seeking again
			is_seeking = true;

			// Close and re-open file (basically seeking to frame 1)
			Close();
			Open();

			// Not actually seeking, so clear these flags
			is_seeking = false;

			// disable seeking for this reader (since it failed)
			enable_seek = false;

			// Update overrides (since closing and re-opening might update these)
			info.has_audio = has_audio_override;
			info.has_video = has_video_override;
		}
	}
}

// Get the PTS for the current video packet
int64_t FFmpegReader::GetPacketPTS() {
	if (packet) {
		int64_t current_pts = packet->pts;
		if (current_pts == AV_NOPTS_VALUE && packet->dts != AV_NOPTS_VALUE)
			current_pts = packet->dts;

		// Return adjusted PTS
		return current_pts;
	} else {
		// No packet, return NO PTS
		return AV_NOPTS_VALUE;
	}
}

// Update PTS Offset (if any)
void FFmpegReader::UpdatePTSOffset() {
	if (pts_offset_seconds != NO_PTS_OFFSET) {
		// Skip this method if we have already set PTS offset
		return;
	}
	pts_offset_seconds = 0.0;
	double video_pts_offset_seconds = 0.0;
	double audio_pts_offset_seconds = 0.0;

	bool has_video_pts = false;
	if (!info.has_video) {
		// Mark as checked
		has_video_pts = true;
	}
	bool has_audio_pts = false;
	if (!info.has_audio) {
		// Mark as checked
		has_audio_pts = true;
	}

	// Loop through the stream (until a packet from all streams is found)
	while (!has_video_pts || !has_audio_pts) {
		// Get the next packet (if any)
		if (GetNextPacket() < 0)
			// Break loop when no more packets found
			break;

		// Get PTS of this packet
		int64_t pts = GetPacketPTS();

		// Video packet
		if (!has_video_pts && packet->stream_index == videoStream) {
			// Get the video packet start time (in seconds)
			video_pts_offset_seconds = 0.0 - (video_pts * info.video_timebase.ToDouble());

			// Is timestamp close to zero (within X seconds)
			// Ignore wildly invalid timestamps (i.e. -234923423423)
			if (std::abs(video_pts_offset_seconds) <= 10.0) {
				has_video_pts = true;
			}
		}
		else if (!has_audio_pts && packet->stream_index == audioStream) {
			// Get the audio packet start time (in seconds)
			audio_pts_offset_seconds = 0.0 - (pts * info.audio_timebase.ToDouble());

			// Is timestamp close to zero (within X seconds)
			// Ignore wildly invalid timestamps (i.e. -234923423423)
			if (std::abs(audio_pts_offset_seconds) <= 10.0) {
				has_audio_pts = true;
			}
		}
	}

	// Do we have all valid timestamps to determine PTS offset?
	if (has_video_pts && has_audio_pts) {
		// Set PTS Offset to the smallest offset
		//	 [  video timestamp  ]
		//		   [  audio timestamp  ]
		//
		//	 ** SHIFT TIMESTAMPS TO ZERO **
		//
		//[  video timestamp  ]
		//	  [  audio timestamp  ]
		//
		// Since all offsets are negative at this point, we want the max value, which
		// represents the closest to zero
		pts_offset_seconds = std::max(video_pts_offset_seconds, audio_pts_offset_seconds);
	}
}

// Convert PTS into Frame Number
int64_t FFmpegReader::ConvertVideoPTStoFrame(int64_t pts) {
	// Apply PTS offset
	int64_t previous_video_frame = current_video_frame;

	// Get the video packet start time (in seconds)
	double video_seconds = (double(pts) * info.video_timebase.ToDouble()) + pts_offset_seconds;

	// Divide by the video timebase, to get the video frame number (frame # is decimal at this point)
	int64_t frame = round(video_seconds * info.fps.ToDouble()) + 1;

	// Keep track of the expected video frame #
	if (current_video_frame == 0)
		current_video_frame = frame;
	else {

		// Sometimes frames are duplicated due to identical (or similar) timestamps
		if (frame == previous_video_frame) {
			// return -1 frame number
			frame = -1;
		} else {
			// Increment expected frame
			current_video_frame++;
		}
	}

	// Return frame #
	return frame;
}

// Convert Frame Number into Video PTS
int64_t FFmpegReader::ConvertFrameToVideoPTS(int64_t frame_number) {
	// Get timestamp of this frame (in seconds)
	double seconds = (double(frame_number - 1) / info.fps.ToDouble()) + pts_offset_seconds;

	// Calculate the # of video packets in this timestamp
	int64_t video_pts = round(seconds / info.video_timebase.ToDouble());

	// Apply PTS offset (opposite)
	return video_pts;
}

// Convert Frame Number into Video PTS
int64_t FFmpegReader::ConvertFrameToAudioPTS(int64_t frame_number) {
	// Get timestamp of this frame (in seconds)
	double seconds = (double(frame_number - 1) / info.fps.ToDouble()) + pts_offset_seconds;

	// Calculate the # of audio packets in this timestamp
	int64_t audio_pts = round(seconds / info.audio_timebase.ToDouble());

	// Apply PTS offset (opposite)
	return audio_pts;
}

// Calculate Starting video frame and sample # for an audio PTS
AudioLocation FFmpegReader::GetAudioPTSLocation(int64_t pts) {
	// Get the audio packet start time (in seconds)
	double audio_seconds = (double(pts) * info.audio_timebase.ToDouble()) + pts_offset_seconds;

	// Divide by the video timebase, to get the video frame number (frame # is decimal at this point)
	double frame = (audio_seconds * info.fps.ToDouble()) + 1;

	// Frame # as a whole number (no more decimals)
	int64_t whole_frame = int64_t(frame);

	// Remove the whole number, and only get the decimal of the frame
	double sample_start_percentage = frame - double(whole_frame);

	// Get Samples per frame
	int samples_per_frame = Frame::GetSamplesPerFrame(whole_frame, info.fps, info.sample_rate, info.channels);

	// Calculate the sample # to start on
	int sample_start = round(double(samples_per_frame) * sample_start_percentage);

	// Protect against broken (i.e. negative) timestamps
	if (whole_frame < 1)
		whole_frame = 1;
	if (sample_start < 0)
		sample_start = 0;

	// Prepare final audio packet location
	AudioLocation location = {whole_frame, sample_start};

	// Compare to previous audio packet (and fix small gaps due to varying PTS timestamps)
	if (previous_packet_location.frame != -1) {
		if (location.is_near(previous_packet_location, samples_per_frame, samples_per_frame)) {
			int64_t orig_frame = location.frame;
			int orig_start = location.sample_start;

			// Update sample start, to prevent gaps in audio
			location.sample_start = previous_packet_location.sample_start;
			location.frame = previous_packet_location.frame;

			// Debug output
			ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::GetAudioPTSLocation (Audio Gap Detected)", "Source Frame", orig_frame, "Source Audio Sample", orig_start, "Target Frame", location.frame, "Target Audio Sample", location.sample_start, "pts", pts);

		} else {
			// Debug output
			ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::GetAudioPTSLocation (Audio Gap Ignored - too big)", "Previous location frame", previous_packet_location.frame, "Target Frame", location.frame, "Target Audio Sample", location.sample_start, "pts", pts);
		}
	}

	// Set previous location
	previous_packet_location = location;

	// Return the associated video frame and starting sample #
	return location;
}

// Create a new Frame (or return an existing one) and add it to the working queue.
std::shared_ptr<Frame> FFmpegReader::CreateFrame(int64_t requested_frame) {
	// Check working cache
	std::shared_ptr<Frame> output = working_cache.GetFrame(requested_frame);

	if (!output) {
		// (re-)Check working cache
		output = working_cache.GetFrame(requested_frame);
		if(output) return output;

		// Create a new frame on the working cache
		output = std::make_shared<Frame>(requested_frame, info.width, info.height, "#000000", Frame::GetSamplesPerFrame(requested_frame, info.fps, info.sample_rate, info.channels), info.channels);
		output->SetPixelRatio(info.pixel_ratio.num, info.pixel_ratio.den); // update pixel ratio
		output->ChannelsLayout(info.channel_layout); // update audio channel layout from the parent reader
		output->SampleRate(info.sample_rate); // update the frame's sample rate of the parent reader

		working_cache.Add(output);

		// Set the largest processed frame (if this is larger)
		if (requested_frame > largest_frame_processed)
			largest_frame_processed = requested_frame;
	}
	// Return frame
	return output;
}

// Determine if frame is partial due to seek
bool FFmpegReader::IsPartialFrame(int64_t requested_frame) {

	// Sometimes a seek gets partial frames, and we need to remove them
	bool seek_trash = false;
	int64_t max_seeked_frame = seek_audio_frame_found; // determine max seeked frame
	if (seek_video_frame_found > max_seeked_frame) {
		max_seeked_frame = seek_video_frame_found;
	}
	if ((info.has_audio && seek_audio_frame_found && max_seeked_frame >= requested_frame) ||
		(info.has_video && seek_video_frame_found && max_seeked_frame >= requested_frame)) {
		seek_trash = true;
	}

	return seek_trash;
}

// Check the working queue, and move finished frames to the finished queue
void FFmpegReader::CheckWorkingFrames(int64_t requested_frame) {

	// Prevent async calls to the following code
	const std::lock_guard<std::recursive_mutex> lock(getFrameMutex);

	// Get a list of current working queue frames in the cache (in-progress frames)
	std::vector<std::shared_ptr<openshot::Frame>> working_frames = working_cache.GetFrames();
	std::vector<std::shared_ptr<openshot::Frame>>::iterator working_itr;

	// Loop through all working queue frames (sorted by frame #)
	for(working_itr = working_frames.begin(); working_itr != working_frames.end(); ++working_itr)
	{
		// Get working frame
		std::shared_ptr<Frame> f = *working_itr;

		// Was a frame found? Is frame requested yet?
		if (!f || f->number > requested_frame) {
			// If not, skip to next one
			continue;
		}

		// Calculate PTS in seconds (of working frame), and the most recent processed pts value
		double frame_pts_seconds = (double(f->number - 1) / info.fps.ToDouble()) + pts_offset_seconds;
		if (!info.has_audio)
			audio_pts_seconds = video_pts_seconds;
		double recent_pts_seconds = std::max(video_pts_seconds, audio_pts_seconds);

		// Determine if video and audio are ready (based on timestamps)
		bool is_video_ready = false;
		bool is_audio_ready = false;
		double recent_pts_diff = recent_pts_seconds - frame_pts_seconds;
		if ((frame_pts_seconds <= video_pts_seconds)
			|| (recent_pts_diff > 1.5)
			|| packet_status.video_eof || packet_status.end_of_file) {
			// Video stream is past this frame (so it must be done)
			// OR video stream is too far behind, missing, or end-of-file
			is_video_ready = true;
			ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::CheckWorkingFrames (video ready)",
											"frame_number", f->number,
											"frame_pts_seconds", frame_pts_seconds,
											"video_pts_seconds", video_pts_seconds,
											"recent_pts_diff", recent_pts_diff);
			if (info.has_video && !f->has_image_data) {
				// Frame has no image data (copy from previous frame)
				// Loop backwards through final frames (looking for the nearest, previous frame image)
				for (int64_t previous_frame = requested_frame - 1; previous_frame > 0; previous_frame--) {
					std::shared_ptr<Frame> previous_frame_instance = final_cache.GetFrame(previous_frame);
					if (previous_frame_instance && previous_frame_instance->has_image_data) {
						// Copy image from last decoded frame
						copyPicture(*f, *previous_frame_instance);
						break;
					}
				}

				if (last_video_frame && !f->has_image_data) {
					// Copy image from last decoded frame
					copyPicture(*f, *last_video_frame);
				} else if (!f->has_image_data) {
					f->AddColor("#000000");
				}
			}
		}

		double audio_pts_diff = audio_pts_seconds - frame_pts_seconds;
		if ((frame_pts_seconds < audio_pts_seconds && audio_pts_diff > 1.0)
		   || (recent_pts_diff > 1.5)
		   || packet_status.audio_eof || packet_status.end_of_file) {
			// Audio stream is past this frame (so it must be done)
			// OR audio stream is too far behind, missing, or end-of-file
			// Adding a bit of margin here, to allow for partial audio packets
			is_audio_ready = true;
			ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::CheckWorkingFrames (audio ready)",
											"frame_number", f->number,
											"frame_pts_seconds", frame_pts_seconds,
											"audio_pts_seconds", audio_pts_seconds,
											"audio_pts_diff", audio_pts_diff,
											"recent_pts_diff", recent_pts_diff);
		}
		bool is_seek_trash = IsPartialFrame(f->number);

		// Adjust for available streams
		if (!info.has_video) is_video_ready = true;
		if (!info.has_audio) is_audio_ready = true;

		// Debug output
		ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::CheckWorkingFrames",
										   "frame_number", f->number,
										   "is_video_ready", is_video_ready,
										   "is_audio_ready", is_audio_ready,
										   "video_eof", packet_status.video_eof,
										   "audio_eof", packet_status.audio_eof,
										   "end_of_file", packet_status.end_of_file);

		// Check if working frame is final
		if ((!packet_status.end_of_file && is_video_ready && is_audio_ready) || packet_status.end_of_file || is_seek_trash) {
			// Debug output
			ZmqLogger::Instance()->AppendDebugMethod("FFmpegReader::CheckWorkingFrames (mark frame as final)",
											"requested_frame", requested_frame,
											"f->number", f->number,
											"is_seek_trash", is_seek_trash,
											"Working Cache Count", working_cache.Count(),
											"Final Cache Count", final_cache.Count(),
											"end_of_file", packet_status.end_of_file);

			if (!is_seek_trash) {
				// Move frame to final cache
				final_cache.Add(f);

				// Remove frame from working cache
				working_cache.Remove(f->number);

				// Update last frame processed
				last_frame = f->number;
			} else {
				// Seek trash, so delete the frame from the working cache, and never add it to the final cache.
				working_cache.Remove(f->number);
			}

		}
	}

	// Clear vector of frames
	working_frames.clear();
	working_frames.shrink_to_fit();
}

// Check for the correct frames per second (FPS) value by scanning the 1st few seconds of video packets.
void FFmpegReader::CheckFPS() {
	if (check_fps) {
		// Do not check FPS more than 1 time
		return;
	} else {
		check_fps = true;
	}

	int frames_per_second[3] = {0,0,0};
	int max_fps_index = sizeof(frames_per_second) / sizeof(frames_per_second[0]);
	int fps_index = 0;

	int all_frames_detected = 0;
	int starting_frames_detected = 0;

	// Loop through the stream
	while (true) {
		// Get the next packet (if any)
		if (GetNextPacket() < 0)
			// Break loop when no more packets found
			break;

		// Video packet
		if (packet->stream_index == videoStream) {
			// Get the video packet start time (in seconds)
			double video_seconds = (double(GetPacketPTS()) * info.video_timebase.ToDouble()) + pts_offset_seconds;
			fps_index = int(video_seconds); // truncate float timestamp to int (second 1, second 2, second 3)

			// Is this video packet from the first few seconds?
			if (fps_index >= 0 && fps_index < max_fps_index) {
				// Yes, keep track of how many frames per second (over the first few seconds)
				starting_frames_detected++;
				frames_per_second[fps_index]++;
			}

			// Track all video packets detected
			all_frames_detected++;
		}
	}

	// Calculate FPS (based on the first few seconds of video packets)
	float avg_fps = 30.0;
	if (starting_frames_detected > 0 && fps_index > 0) {
		avg_fps = float(starting_frames_detected) / std::min(fps_index, max_fps_index);
	}

	// Verify average FPS is a reasonable value
	if (avg_fps < 8.0) {
		// Invalid FPS assumed, so switching to a sane default FPS instead
		avg_fps = 30.0;
	}

	// Update FPS (truncate average FPS to Integer)
	info.fps = Fraction(int(avg_fps), 1);

	// Update Duration and Length
	if (all_frames_detected > 0) {
		// Use all video frames detected to calculate # of frames
		info.video_length = all_frames_detected;
		info.duration = all_frames_detected / avg_fps;
	} else {
		// Use previous duration to calculate # of frames
		info.video_length = info.duration * avg_fps;
	}

	// Update video bit rate
	info.video_bit_rate = info.file_size / info.duration;
}

// Remove AVFrame from cache (and deallocate its memory)
void FFmpegReader::RemoveAVFrame(AVFrame *remove_frame) {
	// Remove pFrame (if exists)
	if (remove_frame) {
#if IS_FFMPEG_3_2
		// pFrame holds a *reference* to the decoder's buffer (see GetAVFrame), not an allocation
		// of its own, so the buffer goes when the reference does. av_frame_free unrefs first, so
		// this is a single call -- and the av_freep(data[0]) the manual allocation needed would
		// now free memory the decoder still owns.
#else
		// Free memory
		av_freep(&remove_frame->data[0]);
#endif
#ifndef WIN32
		AV_FREE_FRAME(&remove_frame);
#endif
	}
}

// Remove AVPacket from cache (and deallocate its memory)
void FFmpegReader::RemoveAVPacket(AVPacket *remove_packet) {
	// deallocate memory for packet
	AV_FREE_PACKET(remove_packet);

	// Delete the object
	delete remove_packet;
}

// Generate JSON string of this object
std::string FFmpegReader::Json() const {

	// Return formatted string
	return JsonValue().toStyledString();
}

// Generate Json::Value for this object
Json::Value FFmpegReader::JsonValue() const {

	// Create root json object
	Json::Value root = ReaderBase::JsonValue(); // get parent properties
	root["type"] = "FFmpegReader";
	root["path"] = path;
	switch (duration_strategy) {
		case DurationStrategy::VideoPreferred:
			root["duration_strategy"] = "VideoPreferred";
			break;
		case DurationStrategy::AudioPreferred:
			root["duration_strategy"] = "AudioPreferred";
			break;
		case DurationStrategy::LongestStream:
		default:
			root["duration_strategy"] = "LongestStream";
			break;
	}

	// return JsonValue
	return root;
}

// Load JSON string into this object
void FFmpegReader::SetJson(const std::string value) {

	// Parse JSON string into JSON objects
	try {
		const Json::Value root = openshot::stringToJson(value);
		// Set all values that match
		SetJsonValue(root);
	}
	catch (const std::exception& e) {
		// Error parsing JSON (or missing keys)
		throw InvalidJSON("JSON is invalid (missing keys or invalid data types)");
	}
}

// Load Json::Value into this object
void FFmpegReader::SetJsonValue(const Json::Value root) {

	// Set parent data
	ReaderBase::SetJsonValue(root);

	// Set data from Json (if key is found)
	if (!root["path"].isNull())
		path = root["path"].asString();
	if (!root["duration_strategy"].isNull()) {
		const std::string strategy = root["duration_strategy"].asString();
		if (strategy == "VideoPreferred") {
			duration_strategy = DurationStrategy::VideoPreferred;
		} else if (strategy == "AudioPreferred") {
			duration_strategy = DurationStrategy::AudioPreferred;
		} else {
			duration_strategy = DurationStrategy::LongestStream;
		}
	}
}
