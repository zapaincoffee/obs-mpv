#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "obs-mpv-source.hpp"
#include "hdr-lut.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <locale>
#include <memory>
#include <sstream>
#include <util/platform.h>
#include <util/threading.h>
#include <util/util_uint64.h>
#include <obs-frontend-api.h>
#include <plugin-support.h>

namespace {

// reply_userdata of asynchronous requests. Load requests use their load id.
constexpr uint64_t REPLY_NONE = 0;
constexpr uint64_t REPLY_SEEK = UINT64_MAX;

// OBS has no layouts for other channel counts, so let mpv remix to these
constexpr const char *OBS_CHANNEL_LAYOUTS = "7.1,5.1,4.1,4.0,2.1,stereo,mono";

constexpr uint64_t NS_PER_SEC = 1000000000ULL;
constexpr uint64_t NS_PER_MS = 1000000ULL;

std::string format_number(double value)
{
	// std::to_string() depends on the global locale (decimal comma)
	std::ostringstream out;
	out.imbue(std::locale::classic());
	out.precision(6);
	out << std::fixed << value;
	return out.str();
}

std::string file_name(const std::string &path)
{
	const size_t slash = path.find_last_of("/\\");
	return slash == std::string::npos ? path : path.substr(slash + 1);
}

const mpv_node *map_get(const mpv_node &map, const char *key)
{
	if (map.format != MPV_FORMAT_NODE_MAP)
		return nullptr;
	for (int i = 0; i < map.u.list->num; i++) {
		if (strcmp(map.u.list->keys[i], key) == 0)
			return &map.u.list->values[i];
	}
	return nullptr;
}

std::string map_string(const mpv_node &map, const char *key)
{
	const mpv_node *node = map_get(map, key);
	return node && node->format == MPV_FORMAT_STRING ? node->u.string : "";
}

int64_t map_int(const mpv_node &map, const char *key, int64_t fallback = 0)
{
	const mpv_node *node = map_get(map, key);
	return node && node->format == MPV_FORMAT_INT64 ? node->u.int64 : fallback;
}

double map_double(const mpv_node &map, const char *key)
{
	const mpv_node *node = map_get(map, key);
	return node && node->format == MPV_FORMAT_DOUBLE ? node->u.double_ : 0.0;
}

bool map_flag(const mpv_node &map, const char *key)
{
	const mpv_node *node = map_get(map, key);
	return node && node->format == MPV_FORMAT_FLAG && node->u.flag;
}

using NamedArgs = std::vector<std::pair<const char *, std::string>>;

// Builds a "loadfile" command. Named arguments are used because the position of
// "options" differs between mpv versions.
template<typename Run> int run_loadfile(const std::string &path, const NamedArgs &options, Run run)
{
	std::vector<char *> option_keys;
	std::vector<mpv_node> option_values;
	for (const auto &option : options) {
		mpv_node value = {};
		value.format = MPV_FORMAT_STRING;
		value.u.string = const_cast<char *>(option.second.c_str());
		option_keys.push_back(const_cast<char *>(option.first));
		option_values.push_back(value);
	}
	mpv_node_list option_list = {(int)option_values.size(), option_values.data(), option_keys.data()};

	const char *keys[] = {"name", "url", "flags", "options"};
	mpv_node values[4] = {};
	values[0].format = values[1].format = values[2].format = MPV_FORMAT_STRING;
	values[0].u.string = const_cast<char *>("loadfile");
	values[1].u.string = const_cast<char *>(path.c_str());
	values[2].u.string = const_cast<char *>("replace");
	values[3].format = MPV_FORMAT_NODE_MAP;
	values[3].u.list = &option_list;

	mpv_node_list list = {4, values, const_cast<char **>(keys)};
	mpv_node command = {};
	command.format = MPV_FORMAT_NODE_MAP;
	command.u.list = &list;
	return run(&command);
}

enum speaker_layout get_speaker_layout(uint32_t channels)
{
	switch (channels) {
	case 1:
		return SPEAKERS_MONO;
	case 2:
		return SPEAKERS_STEREO;
	case 3:
		return SPEAKERS_2POINT1;
	case 4:
		return SPEAKERS_4POINT0;
	case 5:
		return SPEAKERS_4POINT1;
	case 6:
		return SPEAKERS_5POINT1;
	case 8:
		return SPEAKERS_7POINT1;
	default:
		return SPEAKERS_UNKNOWN;
	}
}

uint32_t read_u16(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

uint32_t read_u32(const uint8_t *p)
{
	return read_u16(p) | read_u16(p + 2) << 16;
}

// Splits the byte stream written by mpv's "pcm" output into float samples. mpv
// writes a WAV header each time it opens the output, which tells exactly where
// the format changes and what the new format is.
class PcmStream {
public:
	uint32_t channels = 0;
	uint32_t rate = 0;

	// Calls samples(data, bytes) for PCM and format_changed() before a new format applies
	template<typename Samples, typename FormatChanged>
	void feed(const uint8_t *data, size_t size, Samples samples, FormatChanged format_changed)
	{
		m_pending.insert(m_pending.end(), data, data + size);

		size_t done = 0;
		while (done < m_pending.size()) {
			const size_t header = find_header(done);
			if (header > done && channels > 0)
				samples(m_pending.data() + done, header - done);
			done = header;
			if (done == m_pending.size())
				break;

			const size_t length = parse_header(done, format_changed);
			if (length == 0)
				break; // Incomplete, wait for more data
			done += length;
		}
		m_pending.erase(m_pending.begin(), m_pending.begin() + (ptrdiff_t)done);
	}

private:
	std::vector<uint8_t> m_pending;

	// Position of the next (possibly still incomplete) header, or the end of the data
	size_t find_header(size_t from) const
	{
		static const char magic[] = "RIFF....WAVEfmt ";
		for (size_t pos = from; pos < m_pending.size(); pos++) {
			const void *hit = memchr(m_pending.data() + pos, 'R', m_pending.size() - pos);
			if (!hit)
				break;
			pos = (size_t)(static_cast<const uint8_t *>(hit) - m_pending.data());
			const size_t available = std::min<size_t>(16, m_pending.size() - pos);
			size_t i = 0;
			while (i < available && (magic[i] == '.' || m_pending[pos + i] == (uint8_t)magic[i]))
				i++;
			if (i == available)
				return pos;
		}
		return m_pending.size();
	}

	template<typename FormatChanged> size_t parse_header(size_t start, FormatChanged format_changed)
	{
		const uint8_t *p = m_pending.data() + start;
		const size_t available = m_pending.size() - start;
		if (available < 28)
			return 0;

		size_t pos = 12;
		while (pos + 8 <= available) {
			if (memcmp(p + pos, "data", 4) == 0) {
				channels = read_u16(p + 22);
				rate = read_u32(p + 24);
				format_changed();
				return pos + 8;
			}
			pos += 8 + (size_t)read_u32(p + pos + 4);
		}
		return 0;
	}
};

} // namespace

/* ------------------------------------------------------------------------- */
/* OBS source definition                                                     */

struct obs_source_info ObsMpvSource::make_source_info()
{
	using Self = ObsMpvSource;
	struct obs_source_info info = {};
	info.id = "mpv_source";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_CONTROLLABLE_MEDIA;
	info.icon_type = OBS_ICON_TYPE_MEDIA;
	info.get_name = [](void *) {
		return "MPV Source";
	};
	info.create = [](obs_data_t *settings, obs_source_t *source) -> void * {
		return new Self(source, settings);
	};
	info.destroy = [](void *data) {
		delete static_cast<Self *>(data);
	};
	info.get_width = [](void *data) {
		return static_cast<Self *>(data)->m_width.load();
	};
	info.get_height = [](void *data) {
		return static_cast<Self *>(data)->m_height.load();
	};
	info.get_defaults = get_defaults;
	info.get_properties = get_properties;
	info.update = [](void *data, obs_data_t *settings) {
		static_cast<Self *>(data)->update(settings);
	};
	info.activate = [](void *data) {
		static_cast<Self *>(data)->on_activate();
	};
	info.deactivate = [](void *data) {
		static_cast<Self *>(data)->on_deactivate();
	};
	info.save = [](void *data, obs_data_t *settings) {
		static_cast<Self *>(data)->save_playlist(settings);
	};
	info.media_play_pause = [](void *data, bool pause) {
		if (pause)
			static_cast<Self *>(data)->pause();
		else
			static_cast<Self *>(data)->play();
	};
	info.media_restart = [](void *data) {
		auto self = static_cast<Self *>(data);
		self->playlist_play(std::max(self->get_current_index(), 0));
	};
	info.media_stop = [](void *data) {
		static_cast<Self *>(data)->stop();
	};
	info.media_next = [](void *data) {
		static_cast<Self *>(data)->playlist_next();
	};
	info.media_previous = [](void *data) {
		static_cast<Self *>(data)->playlist_previous();
	};
	info.media_get_duration = [](void *data) {
		return (int64_t)(static_cast<Self *>(data)->get_duration() * 1000.0);
	};
	info.media_get_time = [](void *data) {
		return (int64_t)(static_cast<Self *>(data)->get_time_pos() * 1000.0);
	};
	info.media_set_time = [](void *data, int64_t ms) {
		static_cast<Self *>(data)->seek((double)ms / 1000.0);
	};
	info.media_get_state = [](void *data) {
		return static_cast<Self *>(data)->get_state();
	};
	return info;
}

void ObsMpvSource::get_defaults(obs_data_t *settings)
{
	const SubStyle style;
	obs_data_set_default_bool(settings, "play_on_activate", true);
	obs_data_set_default_bool(settings, "pause_on_deactivate", true);
	obs_data_set_default_string(settings, "picture_size", "fit");
	obs_data_set_default_string(settings, "picture_quality", "light");
	obs_data_set_default_bool(settings, "hwdec", true);
	obs_data_set_default_string(settings, "sub_font", style.font.c_str());
	obs_data_set_default_string(settings, "sub_color", style.color.c_str());
	obs_data_set_default_string(settings, "sub_shadow_color", style.shadow_color.c_str());
	obs_data_set_default_int(settings, "sub_font_size", style.font_size);
	obs_data_set_default_int(settings, "sub_shadow_offset", style.shadow_offset);
	obs_data_set_default_double(settings, "sub_delay", 0.0);
	obs_data_set_default_double(settings, "sub_scale", 1.0);
	obs_data_set_default_double(settings, "sub_pos", 100.0);
}

obs_properties_t *ObsMpvSource::get_properties(void *)
{
	obs_properties_t *props = obs_properties_create();
	obs_property_t *size = obs_properties_add_list(props, "picture_size", "Picture Size", OBS_COMBO_TYPE_LIST,
						       OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(size, "Fit to canvas (black bars)", "fit");
	obs_property_list_add_string(size, "Fill canvas (crops the picture)", "fill");
	obs_property_list_add_string(size, "Size of each file", "file");
	obs_property_t *quality = obs_properties_add_list(props, "picture_quality", "Picture Processing",
							  OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(quality, "Light (low CPU load)", "light");
	obs_property_list_add_string(quality, "High quality scaling (needs a fast CPU)", "high");
	obs_properties_add_path(props, "emergency_image", "Emergency Still", OBS_PATH_FILE,
				"Images (*.png *.jpg *.jpeg *.bmp *.tga *.webp);;All Files (*)", nullptr);
	obs_properties_add_bool(props, "play_on_activate", "Play on Activate");
	obs_properties_add_bool(props, "restart_on_activate", "Restart on Activate");
	obs_properties_add_bool(props, "pause_on_deactivate", "Pause on Deactivate");
	obs_properties_add_bool(props, "auto_obs_fps", "Auto Match OBS FPS");
	obs_properties_add_bool(props, "downmix_to_stereo", "Downmix Audio to Stereo");
	obs_properties_add_bool(props, "hwdec", "Use Hardware Decoding When Available");
	return props;
}

/* ------------------------------------------------------------------------- */
/* Construction                                                              */

ObsMpvSource::ObsMpvSource(obs_source_t *source, obs_data_t *settings) : m_source(source)
{
	m_auto_obs_fps = obs_data_get_bool(settings, "auto_obs_fps");
	m_restart_on_activate = obs_data_get_bool(settings, "restart_on_activate");
	m_play_on_activate = obs_data_get_bool(settings, "play_on_activate");
	m_pause_on_deactivate = obs_data_get_bool(settings, "pause_on_deactivate");
	m_downmix_to_stereo = obs_data_get_bool(settings, "downmix_to_stereo");
	m_hwdec = obs_data_get_bool(settings, "hwdec");
	m_emergency_path = obs_data_get_string(settings, "emergency_image");

	// mpv already delivers every frame when it is due. The frame queue of OBS would
	// add the length of each pause shorter than 2 s as a lasting delay of the picture.
	obs_source_set_async_unbuffered(m_source, true);

	if (init_mpv()) {
		m_event_thread = std::thread(&ObsMpvSource::event_thread_func, this);
		m_render_thread = std::thread(&ObsMpvSource::render_thread_func, this);
	} else {
		// Keep the source (and its saved playlist) alive, but without playback
		obs_log(LOG_ERROR, "Failed to initialize mpv, playback is not available");
	}

	SubStyle style;
	style.font = obs_data_get_string(settings, "sub_font");
	style.color = obs_data_get_string(settings, "sub_color");
	style.shadow_color = obs_data_get_string(settings, "sub_shadow_color");
	style.font_size = (int)obs_data_get_int(settings, "sub_font_size");
	style.shadow_offset = (int)obs_data_get_int(settings, "sub_shadow_offset");
	set_sub_style(style);
	apply_sub_adjustments(settings);
	apply_picture_size(settings);
	apply_quality(settings);

	m_probe_thread = std::thread(&ObsMpvSource::probe_thread_func, this);
	load_playlist(settings);

	m_hotkey_play = obs_hotkey_register_source(m_source, "MPV.Play", "MPV: Play", on_hotkey, this);
	m_hotkey_pause = obs_hotkey_register_source(m_source, "MPV.Pause", "MPV: Pause", on_hotkey, this);
	m_hotkey_stop = obs_hotkey_register_source(m_source, "MPV.Stop", "MPV: Stop", on_hotkey, this);
	m_hotkey_next = obs_hotkey_register_source(m_source, "MPV.Next", "MPV: Play Next Item", on_hotkey, this);
	m_hotkey_prev = obs_hotkey_register_source(m_source, "MPV.Prev", "MPV: Play Previous Item", on_hotkey, this);
	m_hotkey_emergency =
		obs_hotkey_register_source(m_source, "MPV.Emergency", "MPV: Emergency Still", on_hotkey, this);
	m_hotkey_toggle = obs_hotkey_register_source(m_source, "MPV.PlayPause", "MPV: Pause / Resume", on_hotkey, this);
	m_hotkey_cue_up = obs_hotkey_register_source(m_source, "MPV.CueUp", "MPV: Move Next Item Up", on_hotkey, this);
	m_hotkey_cue_down =
		obs_hotkey_register_source(m_source, "MPV.CueDown", "MPV: Move Next Item Down", on_hotkey, this);
	m_hotkey_restart =
		obs_hotkey_register_source(m_source, "MPV.Restart", "MPV: Restart Current Item", on_hotkey, this);
	m_hotkey_volume_up = obs_hotkey_register_source(m_source, "MPV.VolumeUp", "MPV: Volume Up", on_hotkey, this);
	m_hotkey_volume_down =
		obs_hotkey_register_source(m_source, "MPV.VolumeDown", "MPV: Volume Down", on_hotkey, this);
}

bool ObsMpvSource::init_mpv()
{
	m_mpv = mpv_create();
	if (!m_mpv)
		return false;

	mpv_request_log_messages(m_mpv, "info");
	mpv_set_option_string(m_mpv, "vo", "libmpv");
	mpv_set_option_string(m_mpv, "hwdec", m_hwdec ? "auto-copy-safe" : "no");
	// Keep the audio going and drop pictures if the computer is too slow
	mpv_set_option_string(m_mpv, "framedrop", "decoder+vo");
	mpv_set_option_string(m_mpv, "demuxer-max-bytes", "64MiB");
	mpv_set_option_string(m_mpv, "demuxer-max-back-bytes", "16MiB");
	mpv_set_option_string(m_mpv, "idle", "yes");
	// Hold the last frame between files instead of blanking the output
	mpv_set_option_string(m_mpv, "keep-open", "yes");
	// Keep subtitles in the picture, the bars may be masked off in a cinema
	mpv_set_option_string(m_mpv, "sub-use-margins", "no");
	// The software renderer cannot rotate: libmpv 0.41 even aborts when a file
	// (a video or photo of a phone) asks for it. See insert_filters().
	mpv_set_option_string(m_mpv, "vf", "format=rotate=0");
	mpv_set_option_string(m_mpv, "audio-format", "float");
	mpv_set_option_string(m_mpv, "audio-channels", m_downmix_to_stereo ? "stereo" : OBS_CHANNEL_LAYOUTS);

	if (open_audio_pipe()) {
		mpv_set_option_string(m_mpv, "ao", "pcm");
		mpv_set_option_string(m_mpv, "ao-pcm-file", m_pipe_path.c_str());
		mpv_set_option_string(m_mpv, "ao-pcm-waveheader", "yes"); // Required by PcmStream
		m_audio_thread = std::thread(&ObsMpvSource::audio_thread_func, this);
	} else {
		obs_log(LOG_ERROR, "Failed to create the audio pipe, playing without audio");
		mpv_set_option_string(m_mpv, "ao", "null");
	}

	int error = mpv_initialize(m_mpv);
	if (error >= 0) {
		mpv_render_param params[] = {
			{MPV_RENDER_PARAM_API_TYPE, const_cast<char *>(MPV_RENDER_API_TYPE_SW)},
			{MPV_RENDER_PARAM_INVALID, nullptr},
		};
		error = mpv_render_context_create(&m_render_ctx, m_mpv, params);
	}
	if (error < 0) {
		obs_log(LOG_ERROR, "mpv: %s", mpv_error_string(error));
		m_render_ctx = nullptr;
		mpv_terminate_destroy(m_mpv);
		m_mpv = nullptr;
		return false;
	}

	mpv_render_context_set_update_callback(m_render_ctx, on_mpv_render_update, this);

	mpv_observe_property(m_mpv, 0, "time-pos", MPV_FORMAT_DOUBLE);
	mpv_observe_property(m_mpv, 0, "duration", MPV_FORMAT_DOUBLE);
	mpv_observe_property(m_mpv, 0, "pause", MPV_FORMAT_FLAG);
	mpv_observe_property(m_mpv, 0, "eof-reached", MPV_FORMAT_FLAG);
	mpv_observe_property(m_mpv, 0, "track-list", MPV_FORMAT_NONE);
	mpv_observe_property(m_mpv, 0, "dwidth", MPV_FORMAT_NONE);
	mpv_observe_property(m_mpv, 0, "dheight", MPV_FORMAT_NONE);
	return true;
}

ObsMpvSource::~ObsMpvSource()
{
	m_stopping = true;

	{
		std::lock_guard<std::mutex> lock(m_probe_mutex);
		m_probe_queue.clear();
	}
	m_probe_cond.notify_all();
	if (m_probe_thread.joinable())
		m_probe_thread.join();

	{
		std::lock_guard<std::mutex> lock(m_render_mutex);
		m_render_stop = true;
	}
	m_render_cond.notify_all();
	if (m_render_thread.joinable())
		m_render_thread.join();

	if (m_mpv)
		mpv_wakeup(m_mpv);
	if (m_event_thread.joinable())
		m_event_thread.join();

	// The audio thread has to keep reading until mpv is gone, or mpv could block on a full pipe
	m_audio_discard = true;
	if (m_render_ctx)
		mpv_render_context_free(m_render_ctx);
	if (m_mpv)
		mpv_terminate_destroy(m_mpv);

	m_audio_stop = true;
	if (m_audio_thread.joinable())
		m_audio_thread.join();
	close_audio_pipe();
}

/* ------------------------------------------------------------------------- */
/* Settings                                                                  */

void ObsMpvSource::set_property(const char *name, const char *value)
{
	if (m_mpv)
		mpv_set_property_async(m_mpv, REPLY_NONE, name, MPV_FORMAT_STRING, &value);
}

void ObsMpvSource::set_property(const char *name, double value)
{
	if (m_mpv)
		mpv_set_property_async(m_mpv, REPLY_NONE, name, MPV_FORMAT_DOUBLE, &value);
}

// Always change both: mpv reports only the last of several quick changes, and
// nothing at all when that is the value it has reported before.
void ObsMpvSource::set_paused(bool paused)
{
	set_property("pause", paused ? "yes" : "no");
	m_paused = paused;
}

void ObsMpvSource::update(obs_data_t *settings)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);

	m_restart_on_activate = obs_data_get_bool(settings, "restart_on_activate");
	m_play_on_activate = obs_data_get_bool(settings, "play_on_activate");
	m_pause_on_deactivate = obs_data_get_bool(settings, "pause_on_deactivate");
	m_auto_obs_fps = obs_data_get_bool(settings, "auto_obs_fps");
	if (!m_auto_obs_fps)
		m_fps_change_blocked = false;

	const bool downmix = obs_data_get_bool(settings, "downmix_to_stereo");
	if (downmix != m_downmix_to_stereo) {
		m_downmix_to_stereo = downmix;
		set_property("audio-channels", downmix ? "stereo" : OBS_CHANNEL_LAYOUTS);
	}

	const bool hwdec = obs_data_get_bool(settings, "hwdec");
	if (hwdec != m_hwdec) {
		m_hwdec = hwdec;
		set_property("hwdec", hwdec ? "auto-copy-safe" : "no");
	}

	apply_sub_adjustments(settings);
	apply_picture_size(settings);
	apply_quality(settings);

	const char *emergency_path = obs_data_get_string(settings, "emergency_image");
	if (m_emergency_path != emergency_path) {
		m_emergency_path = emergency_path;
		prepare_emergency_picture(); // Now, so it does not delay the button
	}
}

void ObsMpvSource::apply_quality(obs_data_t *settings)
{
	const bool high = strcmp(obs_data_get_string(settings, "picture_quality"), "high") == 0;
	set_property("sws-allow-zimg", high ? "yes" : "no");
	set_property("sws-fast", high ? "no" : "yes");
	set_property("sws-scaler", high ? "lanczos" : "bilinear");
}

void ObsMpvSource::apply_picture_size(obs_data_t *settings)
{
	const std::string value = obs_data_get_string(settings, "picture_size");
	const PictureSize mode = value == "file"   ? PictureSize::File
				 : value == "fill" ? PictureSize::Fill
						   : PictureSize::Fit;
	m_picture_size = mode;
	// At the size of the file there is nothing to letterbox, except for rounding
	set_property("keepaspect", mode == PictureSize::File ? "no" : "yes");
	set_property("panscan", mode == PictureSize::Fill ? 1.0 : 0.0);
	if (m_mpv) {
		m_refit_filters = true;
		mpv_wakeup(m_mpv);
		refresh_video_size();
	}
}

void ObsMpvSource::apply_sub_adjustments(obs_data_t *settings)
{
	{
		std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
		m_sub_delay = obs_data_get_double(settings, "sub_delay");
		const PlaylistItem *item = item_at(m_current_index);
		set_property("sub-delay", m_sub_delay + (item ? item->sub_delay : 0.0));
	}
	const double scale = obs_data_get_double(settings, "sub_scale");
	if (scale > 0.0)
		set_property("sub-scale", scale);
	set_property("sub-pos", obs_data_get_double(settings, "sub_pos"));
}

void ObsMpvSource::set_sub_style(const SubStyle &style)
{
	{
		std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
		m_sub_style = style;
	}
	set_property("sub-font", style.font.c_str());
	set_property("sub-color", style.color.c_str());
	set_property("sub-shadow-color", style.shadow_color.c_str());
	set_property("sub-font-size", (double)style.font_size);
	set_property("sub-shadow-offset", (double)style.shadow_offset);

	obs_data_t *settings = obs_source_get_settings(m_source);
	obs_data_set_string(settings, "sub_font", style.font.c_str());
	obs_data_set_string(settings, "sub_color", style.color.c_str());
	obs_data_set_string(settings, "sub_shadow_color", style.shadow_color.c_str());
	obs_data_set_int(settings, "sub_font_size", style.font_size);
	obs_data_set_int(settings, "sub_shadow_offset", style.shadow_offset);
	obs_data_release(settings);
}

ObsMpvSource::SubStyle ObsMpvSource::get_sub_style() const
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	return m_sub_style;
}

void ObsMpvSource::save_playlist(obs_data_t *settings)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);

	obs_data_array_t *array = obs_data_array_create();
	for (const auto &item : m_playlist) {
		obs_data_t *obj = obs_data_create();
		obs_data_set_string(obj, "path", item.path.c_str());
		if (item.is_scene())
			obs_data_set_string(obj, "scene_uuid", item.scene_uuid.c_str());
		obs_data_set_string(obj, "name", item.name.c_str());
		obs_data_set_double(obj, "duration", item.duration);
		obs_data_set_double(obj, "volume", item.volume);
		obs_data_set_bool(obj, "loop", item.loop_count < 0 || item.loop_count > 1);
		obs_data_set_int(obj, "loop_count", item.loop_count);
		obs_data_set_int(obj, "type", (int)item.type);
		obs_data_set_int(obj, "end_action", (int)item.end_action);
		obs_data_set_double(obj, "still_seconds", item.still_seconds);
		obs_data_set_bool(obj, "is_image", item.is_image);
		obs_data_set_int(obj, "audio_track", item.audio_track);
		obs_data_set_int(obj, "sub_track", item.sub_track);
		obs_data_set_double(obj, "sub_delay", item.sub_delay);
		obs_data_set_string(obj, "ext_sub_path", item.ext_sub_path.c_str());
		obs_data_set_bool(obj, "fade_in_enabled", item.fade_in_enabled);
		obs_data_set_double(obj, "fade_in", item.fade_in);
		obs_data_set_bool(obj, "fade_out_enabled", item.fade_out_enabled);
		obs_data_set_double(obj, "fade_out", item.fade_out);
		obs_data_set_double(obj, "fps", item.fps);
		obs_data_set_int(obj, "audio_channels", item.audio_channels);
		obs_data_set_string(obj, "video_info", item.video_info.c_str());
		obs_data_set_string(obj, "audio_info", item.audio_info.c_str());
		obs_data_array_push_back(array, obj);
		obs_data_release(obj);
	}
	obs_data_set_array(settings, "playlist", array);
	obs_data_array_release(array);
}

void ObsMpvSource::load_playlist(obs_data_t *settings)
{
	obs_data_array_t *array = obs_data_get_array(settings, "playlist");
	if (!array)
		return;

	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	m_playlist.clear();
	const size_t count = obs_data_array_count(array);
	for (size_t i = 0; i < count; i++) {
		obs_data_t *obj = obs_data_array_item(array, i);
		obs_data_set_default_double(obj, "volume", 100.0);
		obs_data_set_default_int(obj, "audio_track", 1);
		obs_data_set_default_int(obj, "sub_track", SUB_TRACK_NONE);
		obs_data_set_default_double(obj, "still_seconds", 10.0);

		PlaylistItem item;
		item.uid = m_next_uid++;
		item.path = obs_data_get_string(obj, "path");
		item.scene_uuid = obs_data_get_string(obj, "scene_uuid");
		item.name = obs_data_get_string(obj, "name");
		item.duration = obs_data_get_double(obj, "duration");
		item.volume = obs_data_get_double(obj, "volume");
		item.loop_count = (int)obs_data_get_int(obj, "loop_count");
		item.type = (ItemType)std::clamp((int)obs_data_get_int(obj, "type"), 0, (int)ItemType::Film);
		item.end_action =
			(EndAction)std::clamp((int)obs_data_get_int(obj, "end_action"), 0, (int)EndAction::Hold);
		item.still_seconds = obs_data_get_double(obj, "still_seconds");
		item.is_image = obs_data_get_bool(obj, "is_image");
		item.audio_track = (int)obs_data_get_int(obj, "audio_track");
		item.sub_track = (int)obs_data_get_int(obj, "sub_track");
		item.sub_delay = obs_data_get_double(obj, "sub_delay");
		item.ext_sub_path = obs_data_get_string(obj, "ext_sub_path");
		item.fade_in_enabled = obs_data_get_bool(obj, "fade_in_enabled");
		item.fade_in = obs_data_get_double(obj, "fade_in");
		item.fade_out_enabled = obs_data_get_bool(obj, "fade_out_enabled");
		item.fade_out = obs_data_get_double(obj, "fade_out");
		item.fps = obs_data_get_double(obj, "fps");
		item.audio_channels = (int)obs_data_get_int(obj, "audio_channels");
		item.video_info = obs_data_get_string(obj, "video_info");
		item.audio_info = obs_data_get_string(obj, "audio_info");

		// Playlists saved by 0.2.x: "fps" was not stored, a loop could be saved
		// without a count, and an external subtitle did not change sub_track
		if (!obs_data_has_user_value(obj, "fps")) {
			if (obs_data_get_bool(obj, "loop") && item.loop_count == 0)
				item.loop_count = -1;
			if (!item.ext_sub_path.empty() && item.sub_track == SUB_TRACK_NONE)
				item.sub_track = SUB_TRACK_EXTERNAL;
		}

		m_playlist.push_back(item);
		if (!item.is_scene())
			queue_probe(item);
		obs_data_release(obj);
	}
	obs_data_array_release(array);
	m_revision++;
}

/* ------------------------------------------------------------------------- */
/* Transport                                                                 */

void ObsMpvSource::on_activate()
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	if (m_ignore_activation.exchange(false) || m_emergency || m_play_state == PlayState::Scene)
		return;
	if (m_restart_on_activate)
		playlist_play(0);
	else if (m_play_on_activate && m_play_state != PlayState::Ended)
		play(); // After the end only the operator decides what comes next
}

void ObsMpvSource::on_deactivate()
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	if (m_pause_on_deactivate)
		pause();
}

void ObsMpvSource::on_hotkey(void *data, obs_hotkey_id id, obs_hotkey_t *, bool pressed)
{
	if (!pressed)
		return;
	auto self = static_cast<ObsMpvSource *>(data);
	if (id == self->m_hotkey_play)
		self->play();
	else if (id == self->m_hotkey_pause)
		self->pause();
	else if (id == self->m_hotkey_stop)
		self->stop();
	else if (id == self->m_hotkey_next)
		self->go();
	else if (id == self->m_hotkey_prev)
		self->playlist_previous();
	else if (id == self->m_hotkey_emergency)
		self->set_emergency(!self->is_emergency());
	else if (id == self->m_hotkey_toggle)
		self->toggle_pause();
	else if (id == self->m_hotkey_cue_up)
		self->move_cue(-1);
	else if (id == self->m_hotkey_cue_down)
		self->move_cue(1);
	else if (id == self->m_hotkey_restart)
		self->seek(0.0);
	else if (id == self->m_hotkey_volume_up)
		self->change_volume(5.0);
	else if (id == self->m_hotkey_volume_down)
		self->change_volume(-5.0);
}

void ObsMpvSource::change_volume(double step)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	if (const PlaylistItem *item = item_at(m_current_index)) {
		item_set_volume(m_current_index, std::clamp(item->volume + step, 0.0, 100.0));
		m_revision++;
	}
}

void ObsMpvSource::toggle_pause()
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	if (m_play_state == PlayState::Opening && !m_emergency)
		m_pause_wanted = !m_pause_wanted;
	else if (is_playing())
		pause();
	else if (is_paused())
		play();
}

bool ObsMpvSource::go(double fade_in_override)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	const uint64_t now = os_gettime_ns();
	const int next = get_next_index();
	if (next < 0 || (m_go_time && now - m_go_time < NS_PER_SEC))
		return false;

	const PlaylistItem *item = item_at(m_current_index);
	const bool film_running = item && m_play_state == PlayState::Loaded && !m_eof &&
				  item->shown_type() == ItemType::Film && get_time_remaining() > 60.0;
	if (film_running && now >= m_go_confirm_until) {
		m_go_confirm_until = now + 3 * NS_PER_SEC;
		return false;
	}
	m_go_confirm_until = 0;
	m_go_time = now;
	playlist_play(next, fade_in_override, true);
	return true;
}

bool ObsMpvSource::is_go_unconfirmed() const
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	return os_gettime_ns() < m_go_confirm_until;
}

void ObsMpvSource::move_cue(int step)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	const int next = get_next_index();
	playlist_cue(next < 0 ? (int)m_playlist.size() - 1 : next + step); // Ignores indexes out of range
}

void ObsMpvSource::play()
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	if (m_emergency) {
		m_emergency_resume = m_play_state != PlayState::Scene;
		set_emergency(false);
	} else if (m_play_state == PlayState::Scene) {
		return; // There is nothing to resume
	} else if (m_play_state == PlayState::Stopped)
		playlist_play(std::max(m_current_index, 0));
	else if (m_play_state == PlayState::Ended)
		playlist_play(std::max(get_next_index(), 0));
	else if (m_play_state == PlayState::Opening)
		m_pause_wanted = false;
	else {
		set_paused(false);
	}
}

void ObsMpvSource::pause()
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	if (is_idle() || m_emergency || m_play_state == PlayState::Scene)
		return;
	if (m_play_state == PlayState::Opening) {
		m_pause_wanted = true; // The options of the file would undo it, see handle_file_loaded()
		return;
	}
	set_paused(true);
}

void ObsMpvSource::stop()
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	m_load_id++;
	m_load_entry = -1;
	m_load_started = false;
	m_play_state = PlayState::Stopped;
	m_eof = false;
	m_time_pos = 0.0;
	m_duration = 0.0;
	m_audio_discard = true;
	m_audio_flush = true;
	m_emergency = false;
	m_take_pending = false;
	m_scene_deadline = 0;
	m_revision++;

	if (m_mpv) {
		const char *cmd[] = {"stop", nullptr};
		mpv_command_async(m_mpv, REPLY_NONE, cmd);
	}

	set_target_size(0, 0);
	std::lock_guard<std::mutex> output_lock(m_output_mutex);
	m_output_covered = false;
	m_output_generation++; // Drops a frame the render thread may be working on
	obs_source_output_video(m_source, nullptr);
}

void ObsMpvSource::seek(double seconds)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	if (!m_mpv || is_idle())
		return;
	if (m_play_state == PlayState::Ended) {
		m_play_state = PlayState::Loaded;
		m_revision++;
	}
	m_eof = false;
	m_audio_discard = true; // Until MPV_EVENT_SEEK
	const std::string target = format_number(std::max(seconds, 0.0));
	const char *cmd[] = {"seek", target.c_str(), "absolute+exact", nullptr};
	mpv_command_async(m_mpv, REPLY_SEEK, cmd);
}

double ObsMpvSource::get_time_pos() const
{
	return m_time_pos;
}

double ObsMpvSource::get_duration() const
{
	return m_duration;
}

double ObsMpvSource::get_time_remaining() const
{
	return std::max(m_duration - m_time_pos, 0.0);
}

double ObsMpvSource::get_playlist_time_remaining() const
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	double total = get_time_remaining();
	const int next = get_next_index();
	if (next >= 0) {
		for (size_t i = (size_t)next; i < m_playlist.size(); i++)
			total += m_playlist[i].duration;
	}
	return total;
}

bool ObsMpvSource::is_idle() const
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	return m_play_state == PlayState::Stopped;
}

bool ObsMpvSource::is_playing() const
{
	const enum obs_media_state state = get_state();
	return state == OBS_MEDIA_STATE_PLAYING || state == OBS_MEDIA_STATE_OPENING;
}

bool ObsMpvSource::is_paused() const
{
	return get_state() == OBS_MEDIA_STATE_PAUSED;
}

enum obs_media_state ObsMpvSource::get_state() const
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	switch (m_play_state) {
	case PlayState::Opening:
		return OBS_MEDIA_STATE_OPENING;
	case PlayState::Loaded:
		// mpv pauses by itself at the end of a file, which is not a user pause
		return m_paused && !m_eof ? OBS_MEDIA_STATE_PAUSED : OBS_MEDIA_STATE_PLAYING;
	case PlayState::Scene:
		return m_emergency ? OBS_MEDIA_STATE_PAUSED : OBS_MEDIA_STATE_PLAYING;
	case PlayState::Ended:
		return OBS_MEDIA_STATE_ENDED;
	default:
		return OBS_MEDIA_STATE_STOPPED;
	}
}

/* ------------------------------------------------------------------------- */
/* Playlist                                                                  */

ObsMpvSource::PlaylistItem *ObsMpvSource::item_at(int index)
{
	return index >= 0 && (size_t)index < m_playlist.size() ? &m_playlist[(size_t)index] : nullptr;
}

bool ObsMpvSource::is_active_item(int index) const
{
	return index == m_current_index && m_play_state != PlayState::Stopped;
}

int ObsMpvSource::playlist_count() const
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	return (int)m_playlist.size();
}

int ObsMpvSource::get_current_index() const
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	return m_current_index;
}

std::vector<ObsMpvSource::PlaylistItem> ObsMpvSource::playlist_snapshot() const
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	return m_playlist;
}

bool ObsMpvSource::playlist_get_item(int index, PlaylistItem &out) const
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	if (index < 0 || (size_t)index >= m_playlist.size())
		return false;
	out = m_playlist[(size_t)index];
	return true;
}

void ObsMpvSource::playlist_add_multiple(const std::vector<std::string> &paths)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	for (const auto &path : paths) {
		PlaylistItem item;
		item.uid = m_next_uid++;
		item.path = path;
		item.name = file_name(path);
		m_playlist.push_back(item);
		queue_probe(item);
	}
	m_revision++;
}

void ObsMpvSource::playlist_add_scene(const std::string &name, const std::string &uuid)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	PlaylistItem item;
	item.uid = m_next_uid++;
	item.name = name;
	item.scene_uuid = uuid;
	m_playlist.push_back(item);
	m_revision++;
}

bool ObsMpvSource::is_scene_item() const
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	return m_play_state == PlayState::Scene;
}

void ObsMpvSource::play_scene_item(const PlaylistItem &item)
{
	// The last picture stays for the transition to the scene
	if (m_play_state == PlayState::Opening) {
		const char *cmd[] = {"stop", nullptr};
		mpv_command_async(m_mpv, REPLY_NONE, cmd);
	}
	set_paused(true);
	m_load_entry = -1;
	m_play_state = PlayState::Scene;
	m_duration = 0.0;
	m_audio_flush = true;
	m_take_pending = false;
	if (item.shown_end_action() == EndAction::Continue) {
		m_scene_deadline = os_gettime_ns() + (uint64_t)(std::max(item.still_seconds, 0.1) * 1e9);
		mpv_wakeup(m_mpv);
	}
	switch_program(item.scene_uuid);
}

// Switches the OBS program to a scene; empty = the scene that contains this source
void ObsMpvSource::switch_program(const std::string &scene_uuid)
{
	struct Task {
		obs_weak_source_t *source;
		std::string scene_uuid;
	};
	auto task = new Task{obs_source_get_weak_source(m_source), scene_uuid};
	obs_queue_task(
		OBS_TASK_UI,
		[](void *param) {
			std::unique_ptr<Task> task(static_cast<Task *>(param));
			obs_source_t *source = obs_weak_source_get_source(task->source);
			obs_weak_source_release(task->source);
			auto self = source ? static_cast<ObsMpvSource *>(obs_obj_get_data(source)) : nullptr;
			if (!self) {
				obs_source_release(source);
				return;
			}

			struct Search {
				obs_source_t *source;
				bool found;
			};
			auto contains_source = [source](obs_source_t *scene) {
				Search search = {source, false};
				if (scene)
					obs_source_enum_full_tree(
						scene,
						[](obs_source_t *, obs_source_t *child, void *data) {
							auto search = static_cast<Search *>(data);
							search->found = search->found || child == search->source;
						},
						&search);
				return search.found;
			};

			obs_source_t *program = obs_frontend_get_current_scene();
			const bool at_home = contains_source(program);
			if (at_home)
				self->m_home_scene = obs_source_get_uuid(program);

			obs_source_t *target = nullptr;
			if (!task->scene_uuid.empty()) {
				target = obs_get_source_by_uuid(task->scene_uuid.c_str());
			} else if (!at_home) {
				target = obs_get_source_by_uuid(self->m_home_scene.c_str());
				if (!contains_source(target)) {
					obs_source_release(target);
					target = nullptr;
					struct obs_frontend_source_list scenes = {};
					obs_frontend_get_scenes(&scenes);
					for (size_t i = 0; i < scenes.sources.num && !target; i++) {
						if (contains_source(scenes.sources.array[i]))
							target = obs_source_get_ref(scenes.sources.array[i]);
					}
					obs_frontend_source_list_free(&scenes);
				}
			}

			if (target && target != program) {
				if (!obs_source_active(source) && contains_source(target))
					self->m_ignore_activation = true;
				obs_frontend_set_current_scene(target);
			} else if (!target && !(at_home && task->scene_uuid.empty())) {
				obs_log(LOG_WARNING, "The scene to switch to does not exist");
			}
			obs_source_release(target);
			obs_source_release(program);
			obs_source_release(source);
		},
		task, false);
}

void ObsMpvSource::playlist_remove(int index)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	if (!item_at(index))
		return;
	m_playlist.erase(m_playlist.begin() + index);
	if (index == m_current_index) {
		// Continue with the item that followed, not from the beginning
		if (!is_cued() && item_at(index))
			m_cued_uid = m_playlist[(size_t)index].uid;
		m_current_index = -1;
		stop();
	} else if (index < m_current_index) {
		m_current_index--;
	}
	m_revision++;
}

void ObsMpvSource::playlist_move(int from, int to)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	if (!item_at(from) || !item_at(to) || from == to)
		return;

	const PlaylistItem item = m_playlist[(size_t)from];
	m_playlist.erase(m_playlist.begin() + from);
	m_playlist.insert(m_playlist.begin() + to, item);

	if (m_current_index == from)
		m_current_index = to;
	else if (from < m_current_index && to >= m_current_index)
		m_current_index--;
	else if (from > m_current_index && to <= m_current_index)
		m_current_index++;
	m_revision++;
}

void ObsMpvSource::playlist_play(int index, double fade_in_override, bool take)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	const PlaylistItem *item = item_at(index);
	if (!item || !m_mpv)
		return;

	obs_log(LOG_INFO, "Playing playlist item %d", index);

	// Coming from a scene always means going back to the video
	m_take_pending = m_take_pending || take || m_play_state == PlayState::Scene;
	m_scene_deadline = 0;
	if (item->is_scene()) {
		const bool covered = m_emergency.exchange(false);
		m_load_id++;
		m_load_started = false;
		m_current_index = index;
		m_cued_uid = 0;
		m_eof = false;
		m_time_pos = 0.0;
		m_audio_discard = true;
		m_revision++;
		play_scene_item(*item);
		if (covered) {
			std::lock_guard<std::mutex> output_lock(m_output_mutex);
			m_output_covered = false;
			m_output_generation++;
		}
		return;
	}

	NamedArgs options;
	options.emplace_back("pause", "no");
	options.emplace_back("aid", item->audio_track < 0    ? "no"
				    : item->audio_track == 0 ? "auto"
							     : std::to_string(item->audio_track));
	options.emplace_back("sid", item->sub_track > 0 ? std::to_string(item->sub_track) : "no");
	options.emplace_back("sub-delay", format_number(m_sub_delay + item->sub_delay));
	options.emplace_back("loop-file", item->loop_count < 0   ? "inf"
					  : item->loop_count > 1 ? std::to_string(item->loop_count - 1)
								 : "no");

	// Ignored by mpv unless the file is an image
	options.emplace_back("image-display-duration", item->end_action == EndAction::Continue && item->loop_count >= 0
							       ? format_number(std::max(item->still_seconds, 0.1))
							       : "inf");

	const double fade_in = fade_in_override > 0.0 ? fade_in_override : item->fade_in_enabled ? item->fade_in : 0.0;
	std::string filters;
	if (fade_in > 0.0)
		filters = "lavfi=[afade=t=in:st=0:d=" + format_number(fade_in) + "]";
	if (item->fade_out_enabled && item->fade_out > 0.0 && item->duration > item->fade_out) {
		if (!filters.empty())
			filters += ",";
		filters += "lavfi=[afade=t=out:st=" + format_number(item->duration - item->fade_out) +
			   ":d=" + format_number(item->fade_out) + "]";
	}
	options.emplace_back("af", filters);

	m_load_id++;
	m_load_entry = -1;
	m_load_started = false;
	m_pause_wanted = false;
	m_current_index = index;
	m_cued_uid = 0;
	if (m_emergency) {
		// The still stays until the first frame of the file
		m_emergency = false;
		std::lock_guard<std::mutex> output_lock(m_output_mutex);
		m_output_covered = false;
		m_output_generation++;
	}
	m_play_state = PlayState::Opening;
	m_eof = false;
	m_time_pos = 0.0;
	m_duration = item->duration;
	m_audio_discard = true; // Until the new file starts
	m_revision++;

	set_property("volume", item->volume);
	set_paused(false);
	run_loadfile(item->path, options,
		     [this](mpv_node *command) { return mpv_command_node_async(m_mpv, m_load_id, command); });
}

void ObsMpvSource::playlist_restart_with_fade(double fade_sec)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	playlist_play(m_current_index, fade_sec);
}

void ObsMpvSource::playlist_next(double fade_in_override)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	playlist_play(get_next_index(), fade_in_override); // Does nothing on the last item
}

int ObsMpvSource::get_next_index() const
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	for (size_t i = 0; m_cued_uid && i < m_playlist.size(); i++) {
		if (m_playlist[i].uid == m_cued_uid)
			return (int)i;
	}
	const int next = m_play_state == PlayState::Stopped ? std::max(m_current_index, 0) : m_current_index + 1;
	return (size_t)next < m_playlist.size() ? next : -1;
}

void ObsMpvSource::playlist_cue(int index)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	if (const PlaylistItem *item = item_at(index)) {
		m_cued_uid = item->uid;
		m_revision++;
	}
}

bool ObsMpvSource::is_cued() const
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	return std::any_of(m_playlist.begin(), m_playlist.end(),
			   [this](const PlaylistItem &item) { return item.uid == m_cued_uid; });
}

ObsMpvSource::ItemType ObsMpvSource::PlaylistItem::shown_type() const
{
	constexpr double FILM_SECONDS = 10 * 60;
	if (is_scene())
		return ItemType::Scene;
	if (type != ItemType::Auto)
		return type;
	return is_image ? ItemType::Still : duration >= FILM_SECONDS ? ItemType::Film : ItemType::Clip;
}

ObsMpvSource::EndAction ObsMpvSource::PlaylistItem::shown_end_action() const
{
	if (is_scene())
		return end_action == EndAction::Continue ? EndAction::Continue : EndAction::Hold;
	if (loop_count < 0)
		return EndAction::Loop;
	if (end_action != EndAction::Auto)
		return end_action;
	return is_image ? EndAction::Hold : EndAction::Continue;
}

void ObsMpvSource::item_set_type(int index, ItemType type)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	if (PlaylistItem *item = item_at(index)) {
		item->type = type;
		m_revision++;
	}
}

void ObsMpvSource::item_set_end_action(int index, EndAction action)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	PlaylistItem *item = item_at(index);
	if (!item)
		return;
	if (action != EndAction::Loop)
		item->end_action = action;
	if (action == EndAction::Loop || item->loop_count < 0)
		item_set_loop_count(index, action == EndAction::Loop ? -1 : 1);
	item_set_still_seconds(index, item->still_seconds);
}

void ObsMpvSource::item_set_still_seconds(int index, double seconds)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	if (PlaylistItem *item = item_at(index)) {
		item->still_seconds = seconds;
		if (is_active_item(index))
			set_property("image-display-duration",
				     item->end_action == EndAction::Continue && item->loop_count >= 0
					     ? format_number(std::max(seconds, 0.1)).c_str()
					     : "inf");
		if (index == m_current_index && m_play_state == PlayState::Scene) {
			m_scene_deadline = item->shown_end_action() == EndAction::Continue
						   ? os_gettime_ns() + (uint64_t)(std::max(seconds, 0.1) * 1e9)
						   : 0;
			mpv_wakeup(m_mpv);
		}
		m_revision++;
	}
}

void ObsMpvSource::playlist_previous()
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	playlist_play(m_current_index - 1); // Does nothing on the first item
}

void ObsMpvSource::item_set_volume(int index, double volume)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	if (PlaylistItem *item = item_at(index)) {
		item->volume = volume;
		if (is_active_item(index))
			set_property("volume", volume);
	}
}

void ObsMpvSource::item_set_audio_track(int index, int track)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	if (PlaylistItem *item = item_at(index)) {
		item->audio_track = track;
		if (is_active_item(index))
			set_property("aid", track < 0 ? "no" : std::to_string(track).c_str());
	}
}

void ObsMpvSource::apply_external_sub(const std::string &path)
{
	// "cached" selects the track if the same file was already added
	const char *cmd[] = {"sub-add", path.c_str(), "cached", nullptr};
	if (m_mpv)
		mpv_command_async(m_mpv, REPLY_NONE, cmd);
}

void ObsMpvSource::apply_sub_track(const PlaylistItem &item)
{
	if (item.sub_track == SUB_TRACK_EXTERNAL && !item.ext_sub_path.empty())
		apply_external_sub(item.ext_sub_path);
	else
		set_property("sid", item.sub_track > 0 ? std::to_string(item.sub_track).c_str() : "no");
}

void ObsMpvSource::item_set_sub_track(int index, int track)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	if (PlaylistItem *item = item_at(index)) {
		item->sub_track = track;
		// While opening, handle_file_loaded() applies it
		if (is_active_item(index) && m_play_state != PlayState::Opening)
			apply_sub_track(*item);
	}
}

void ObsMpvSource::item_set_sub_delay(int index, double seconds)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	if (PlaylistItem *item = item_at(index)) {
		item->sub_delay = seconds;
		if (is_active_item(index) && m_play_state != PlayState::Opening)
			set_property("sub-delay", m_sub_delay + seconds);
	}
}

void ObsMpvSource::item_set_external_sub(int index, const std::string &path)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	if (PlaylistItem *item = item_at(index)) {
		item->ext_sub_path = path;
		item_set_sub_track(index, SUB_TRACK_EXTERNAL);
		m_revision++;
	}
}

void ObsMpvSource::item_set_loop_count(int index, int count)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	if (PlaylistItem *item = item_at(index)) {
		item->loop_count = count;
		if (is_active_item(index))
			set_property("loop-file", count < 0   ? "inf"
						  : count > 1 ? std::to_string(count - 1).c_str()
							      : "no");
		m_revision++;
	}
}

void ObsMpvSource::item_set_fade_in(int index, bool enabled, double seconds)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	if (PlaylistItem *item = item_at(index)) {
		item->fade_in_enabled = enabled;
		item->fade_in = seconds;
	}
}

void ObsMpvSource::item_set_fade_out(int index, bool enabled, double seconds)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	if (PlaylistItem *item = item_at(index)) {
		item->fade_out_enabled = enabled;
		item->fade_out = seconds;
	}
}

/* ------------------------------------------------------------------------- */
/* mpv events                                                                */

void ObsMpvSource::event_thread_func()
{
	os_set_thread_name("obs-mpv: events");

	uint64_t end_deadline = 0;
	while (!m_stopping) {
		bool scene_timer;
		{
			std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
			if (m_scene_deadline && !m_emergency && os_gettime_ns() >= m_scene_deadline) {
				m_scene_deadline = 0;
				playlist_play(get_next_index());
			}
			scene_timer = m_scene_deadline != 0;
		}
		const double timeout = end_deadline ? 0.01 : scene_timer || m_filter_deadline ? 0.05 : -1.0;
		const mpv_event *event = mpv_wait_event(m_mpv, timeout);
		if (event->event_id == MPV_EVENT_SHUTDOWN)
			break;
		if (event->event_id != MPV_EVENT_NONE)
			handle_event(event);
		if (m_filter_deadline || m_refit_filters.exchange(false))
			refresh_filters(false);

		// mpv is done with the file, but the end of its audio may still be queued
		bool ended;
		{
			std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
			ended = m_eof && m_play_state == PlayState::Loaded;
		}
		if (!ended) {
			end_deadline = 0;
			continue;
		}
		const uint64_t now = os_gettime_ns();
		if (!end_deadline) {
			end_deadline = now + 5 * NS_PER_SEC;
			m_audio_drained = false;
		} else if (m_audio_drained || now >= end_deadline) {
			end_deadline = 0;
			advance_after_end();
		}
	}
}

void ObsMpvSource::advance_after_end()
{
	{
		std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
		if (!m_eof || m_play_state != PlayState::Loaded)
			return; // The user did something else in the meantime
		const PlaylistItem *item = item_at(m_current_index);
		if (m_emergency)
			return;
		const PlaylistItem *next = item_at(get_next_index());
		// Do not take over the program while something else is shown on purpose
		const bool allowed = next && (!next->is_scene() || is_in_program());
		if (item && item->shown_end_action() != EndAction::Hold && allowed) {
			playlist_play(get_next_index());
			return;
		}
		m_play_state = PlayState::Ended;
		m_revision++;
	}
	obs_source_media_ended(m_source);
}

void ObsMpvSource::handle_event(const mpv_event *event)
{
	switch (event->event_id) {
	case MPV_EVENT_LOG_MESSAGE: {
		auto msg = static_cast<const mpv_event_log_message *>(event->data);
		const int level = msg->log_level <= MPV_LOG_LEVEL_ERROR  ? LOG_ERROR
				  : msg->log_level <= MPV_LOG_LEVEL_WARN ? LOG_WARNING
									 : LOG_INFO;
		std::string text = msg->text;
		text.erase(text.find_last_not_of(" \r\n") + 1);
		if (!text.empty())
			obs_log(level, "[libmpv] %s: %s", msg->prefix, text.c_str());
		break;
	}

	case MPV_EVENT_COMMAND_REPLY: {
		if (event->reply_userdata == REPLY_SEEK) {
			if (event->error < 0)
				m_audio_discard = false; // There will be no MPV_EVENT_SEEK
			break;
		}
		if (event->reply_userdata == REPLY_NONE) {
			if (event->error < 0)
				obs_log(LOG_WARNING, "mpv command failed: %s", mpv_error_string(event->error));
			break;
		}
		std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
		if (event->reply_userdata != m_load_id)
			break;
		auto reply = static_cast<const mpv_event_command *>(event->data);
		m_load_entry = event->error >= 0 ? map_int(reply->result, "playlist_entry_id", -1) : -1;
		if (event->error < 0) {
			obs_log(LOG_ERROR, "Failed to load file: %s", mpv_error_string(event->error));
			m_play_state = PlayState::Stopped;
			m_revision++;
		}
		break;
	}

	case MPV_EVENT_START_FILE: {
		auto start = static_cast<const mpv_event_start_file *>(event->data);
		std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
		if (start->playlist_entry_id != m_load_entry)
			break;
		m_load_started = true;
		m_eof = false;
		set_target_size(0, 0);
		m_filters_checked = false;
		m_filter_deadline = 0;
		m_filter_nudge = 0;
		m_filters.clear();
		m_hdr_failed = false;
		{
			std::lock_guard<std::mutex> render_lock(m_render_mutex);
			m_render_hold = true;
		}
		m_paced_by_video = true; // Until the tracks are known
		m_video_started = false;
		m_audio_flush = true;
		m_audio_discard = false;
		break;
	}

	case MPV_EVENT_FILE_LOADED:
		handle_file_loaded();
		break;

	case MPV_EVENT_END_FILE: {
		auto end = static_cast<const mpv_event_end_file *>(event->data);
		if (end->reason != MPV_END_FILE_REASON_ERROR && end->reason != MPV_END_FILE_REASON_EOF)
			break;
		{
			std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
			if (!m_load_started || end->playlist_entry_id != m_load_entry)
				break;
			if (end->reason == MPV_END_FILE_REASON_ERROR)
				obs_log(LOG_WARNING, "Skipping file that cannot be played: %s",
					mpv_error_string(end->error));
			// Unplayable file: continue with the rest of the playlist
			const int next = get_next_index();
			const PlaylistItem *item = item_at(next);
			if (item && (!item->is_scene() || m_take_pending || is_in_program())) {
				playlist_play(next);
				break;
			}
			m_play_state = PlayState::Stopped;
			m_revision++;
		}
		obs_source_media_ended(m_source);
		break;
	}

	case MPV_EVENT_SEEK:
		// Also sent when a file loops; only seeks requested by us make audio obsolete
		if (m_audio_discard && !is_idle()) {
			std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
			if (m_load_started) {
				m_video_started = false;
				m_audio_flush = true;
				m_audio_discard = false;
			}
		}
		break;

	case MPV_EVENT_VIDEO_RECONFIG:
		refresh_filters(false);
		refresh_video_size();
		break;

	case MPV_EVENT_PLAYBACK_RESTART: {
		m_video_started = true;
		{
			// Playback starts at this moment. The next frames are late, because mpv
			// writes a second of sound first.
			double position = 0.0;
			if (!m_paused && mpv_get_property(m_mpv, "time-pos", MPV_FORMAT_DOUBLE, &position) >= 0) {
				const uint64_t now = os_gettime_ns();
				std::lock_guard<std::mutex> av_lock(m_av_mutex);
				m_av_start.time = now;
				m_av_start.audio = (int64_t)(position * 1e9);
				m_av_start.video =
					(int64_t)now - m_av_start.audio + (int64_t)(obs_get_frame_interval_ns() / 2);
				m_av_start.flushes = m_audio_flushes;
			}
		}
		refresh_filters(true);
		refresh_video_size();
		// The first picture is ready, so the transition does not show the old one
		std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
		if (m_load_started && m_take_pending) {
			m_take_pending = false;
			if (!is_in_program())
				switch_program("");
		}
		break;
	}

	case MPV_EVENT_PROPERTY_CHANGE: {
		auto prop = static_cast<const mpv_event_property *>(event->data);
		const bool has_double = prop->format == MPV_FORMAT_DOUBLE;
		const bool flag = prop->format == MPV_FORMAT_FLAG && *static_cast<int *>(prop->data);
		std::unique_lock<std::recursive_mutex> lock(m_state_mutex);
		if (strcmp(prop->name, "pause") == 0) {
			m_paused = flag;
		} else if (strcmp(prop->name, "track-list") == 0) {
			lock.unlock();
			refresh_tracks();
		} else if (strcmp(prop->name, "dwidth") == 0 || strcmp(prop->name, "dheight") == 0) {
			lock.unlock();
			refresh_video_size();
		} else if (m_load_started) { // Ignore values of a file that is being replaced
			if (strcmp(prop->name, "time-pos") == 0) {
				if (has_double) {
					const double position = *static_cast<double *>(prop->data);
					m_time_pos = std::max(position, 0.0);
					lock.unlock();
					measure_av(position);
				}
			} else if (strcmp(prop->name, "duration") == 0) {
				if (has_double)
					m_duration = *static_cast<double *>(prop->data);
			} else if (strcmp(prop->name, "eof-reached") == 0) {
				m_eof = flag;
			}
		}
		break;
	}

	default:
		break;
	}
}

// mpv reports a frame before it is due and OBS shows it with its next own frame.
// The delay was measured at the output of OBS with 24 to 60 fps on both sides.
int64_t ObsMpvSource::display_delay() const
{
	return (int64_t)(std::min(m_frame_interval, 0.042) * 0.75e9) + (int64_t)(obs_get_frame_interval_ns() / 2);
}

void ObsMpvSource::measure_av(double position)
{
	const uint32_t rate = m_audio_rate;
	if (m_paused || !m_video_started || !m_paced_by_video || !rate)
		return;

	AvSample sample;
	sample.time = os_gettime_ns();
	sample.video = (int64_t)sample.time - (int64_t)(position * 1e9);
	const double interval = position - m_last_position;
	if (interval > 0.004 && interval < 0.1)
		m_frame_interval = interval;
	m_last_position = position;
	sample.video += display_delay();
	sample.flushes = m_audio_flushes;
	// The end of what mpv has written to the pipe
	double written = 0.0;
	if (mpv_get_property(m_mpv, "audio-pts", MPV_FORMAT_DOUBLE, &written) < 0)
		return;
	sample.audio = (int64_t)(written * 1e9) - (int64_t)util_mul_div64(m_audio_received, NS_PER_SEC, rate);

	std::lock_guard<std::mutex> lock(m_av_mutex);
	m_av = sample;
}

void ObsMpvSource::handle_file_loaded()
{
	refresh_tracks();
	refresh_video_size();
	double duration = 0.0;
	mpv_get_property(m_mpv, "duration", MPV_FORMAT_DOUBLE, &duration);

	{
		std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
		PlaylistItem *item = item_at(m_current_index);
		if (!m_load_started || !item)
			return;
		m_play_state = PlayState::Loaded;
		m_duration = duration;
		m_revision++;
		if (item->sub_track == SUB_TRACK_EXTERNAL)
			apply_sub_track(*item);
		if (m_auto_obs_fps)
			match_obs_fps(item->fps);
		set_property("sub-delay", m_sub_delay + item->sub_delay); // Could have changed while opening
		if (m_emergency || m_pause_wanted)
			set_paused(true);
	}
	obs_source_media_started(m_source);
}

void ObsMpvSource::refresh_tracks()
{
	std::string ext_sub_path;
	uint64_t load_id;
	{
		std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
		const PlaylistItem *item = item_at(m_current_index);
		if (!m_load_started || !item)
			return;
		ext_sub_path = item->ext_sub_path;
		load_id = m_load_id;
	}

	FileMetadata meta;
	read_tracks(m_mpv, ext_sub_path, meta);
	if (meta.audio_tracks.empty() && meta.video_info.empty())
		return; // Between files

	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	PlaylistItem *item = item_at(m_current_index);
	if (load_id != m_load_id || !item)
		return;
	m_paced_by_video = meta.has_moving_video;
	item->audio_tracks = meta.audio_tracks;
	item->sub_tracks = meta.sub_tracks;
	item->is_image = meta.is_image;
	if (meta.fps > 0.0)
		item->fps = meta.fps;
	m_revision++;
}

// The software renderer of mpv does not convert HDR, it would look grey, and does
// not rotate. What a picture needs is known only after the first frame has been
// decoded, so nothing is shown until then.
void ObsMpvSource::refresh_filters(bool started)
{
	{
		std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
		if (!m_load_started)
			return;
	}
	auto text = [this](const char *property) {
		char *value = mpv_get_property_string(m_mpv, property);
		const std::string result = value ? value : "";
		mpv_free(value);
		return result;
	};
	auto number = [this](const char *property) {
		int64_t value = 0;
		mpv_get_property(m_mpv, property, MPV_FORMAT_INT64, &value);
		return value;
	};

	const std::string gamma = text("video-params/gamma");
	auto is_hdr = [this](const std::string &name) {
		return !m_hdr_failed && (name == "pq" || name == "hlg");
	};
	const bool hdr = is_hdr(gamma);
	const int rotation = (int)number("video-params/rotate");
	if (!gamma.empty() && (!m_filters_checked || !m_filters.empty())) {
		m_filters_checked = true;
		if ((hdr || rotation) && insert_filters(hdr ? gamma : "", rotation)) {
			m_filter_deadline = os_gettime_ns() + 2 * NS_PER_SEC;
			m_filter_nudge = os_gettime_ns() + 150 * NS_PER_MS;
		}
	}

	// Another event follows when the filters work. A wrong picture is better than none.
	const std::string shown = text("video-out-params/gamma");
	bool ready = !gamma.empty() && !shown.empty() && !is_hdr(shown);
	if (rotation == 90 || rotation == 270) {
		const int64_t width = number("video-params/w"), height = number("video-params/h");
		const int64_t shown_width = number("video-out-params/w"), shown_height = number("video-out-params/h");
		if (width != height && (width > height) == (shown_width > shown_height))
			ready = false;
	}
	// Upside down there is no difference to see in the parameters, so give it some time
	if (rotation == 180 && m_filter_deadline && os_gettime_ns() + 1800 * NS_PER_MS < m_filter_deadline)
		ready = false;
	// Some versions of mpv do not send a still through filters added after it was decoded
	if (m_filter_nudge && os_gettime_ns() > m_filter_nudge) {
		std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
		const PlaylistItem *item = item_at(m_current_index);
		if (!ready && m_load_started && item && item->is_image) {
			const char *cmd[] = {"seek", "0", "absolute+exact", nullptr};
			mpv_command_async(m_mpv, REPLY_NONE, cmd);
		}
		m_filter_nudge = 0;
	}
	if (ready || (started && !m_filter_deadline) || (m_filter_deadline && os_gettime_ns() > m_filter_deadline)) {
		m_filter_deadline = 0;
		show_picture();
	}
}

// Returns true if the filters have changed
bool ObsMpvSource::insert_filters(const std::string &gamma, int rotation)
{
	auto number = [this](const char *property) {
		double value = 0.0;
		mpv_get_property(m_mpv, property, MPV_FORMAT_DOUBLE, &value);
		return value;
	};
	struct Filter {
		const char *name;
		NamedArgs params;
	};
	std::vector<Filter> filters = {{"format", {{"rotate", "0"}}}};

	if (!gamma.empty()) {
		// Fewer pixels to convert: nothing larger than the OBS canvas is needed
		struct obs_video_info ovi;
		if (m_picture_size != PictureSize::File && obs_get_video_info(&ovi)) {
			double display_width = number("video-params/dw"), display_height = number("video-params/dh");
			if (rotation == 90 || rotation == 270)
				std::swap(display_width, display_height);
			const double wide = ovi.base_width / std::max(display_width, 1.0);
			const double high = ovi.base_height / std::max(display_height, 1.0);
			const double scale = m_picture_size == PictureSize::Fill ? std::max(wide, high)
										 : std::min(wide, high);
			auto scaled = [&](const char *property) {
				return std::to_string(std::max(std::lround(number(property) * scale / 2.0), 1L) * 2);
			};
			if (scale < 1.0)
				filters.push_back({"lavfi-scale",
						   {{"w", scaled("video-params/w")},
						    {"h", scaled("video-params/h")},
						    {"flags", "bicubic"}}});
		}
	}

	if (rotation == 90 || rotation == 270) {
		filters.push_back({"lavfi-transpose", {{"dir", rotation == 90 ? "clock" : "cclock"}}});
	} else if (rotation == 180) {
		filters.push_back({"lavfi-hflip", {}});
		filters.push_back({"lavfi-vflip", {}});
	}

	if (!gamma.empty()) {
		double brightest = number("video-params/max-cll");
		if (brightest <= 0.0)
			brightest = number("video-params/max-luma");
		if (brightest >= 10000.0) // The limit of PQ, mpv reports it for files that do not say
			brightest = 0.0;
		const std::string table = hdr_lut::table_path(gamma == "hlg", hdr_lut::table_peak(brightest));
		if (table.empty()) {
			obs_log(LOG_WARNING, "Could not write the HDR conversion table, HDR will look grey");
			m_hdr_failed = true;
		} else {
			filters.push_back({"lut3d", {{"file", table}}});
			filters.push_back({"format", {{"gamma", "bt.1886"}, {"primaries", "bt.709"}}});
		}
	}

	std::string description;
	for (const Filter &filter : filters) {
		description += std::string(description.empty() ? "" : ", ") + filter.name;
		for (const auto &param : filter.params)
			description += std::string(" ") + param.first + "=" + param.second;
	}
	if (description == m_filters)
		return false;
	m_filters = description;

	// As nodes, because no character of the path is special there
	const size_t count = filters.size();
	std::vector<std::vector<char *>> param_keys(count);
	std::vector<std::vector<mpv_node>> param_values(count), entries(count);
	std::vector<mpv_node_list> param_lists(count), entry_lists(count);
	std::vector<mpv_node> nodes(count);
	char name_key[] = "name", params_key[] = "params";
	char *entry_keys[] = {name_key, params_key};
	auto string_node = [](const char *text) {
		mpv_node node = {};
		node.format = MPV_FORMAT_STRING;
		node.u.string = const_cast<char *>(text);
		return node;
	};
	for (size_t i = 0; i < count; i++) {
		for (const auto &param : filters[i].params) {
			param_keys[i].push_back(const_cast<char *>(param.first));
			param_values[i].push_back(string_node(param.second.c_str()));
		}
		param_lists[i] = {(int)param_values[i].size(), param_values[i].data(), param_keys[i].data()};
		mpv_node params = {};
		params.format = MPV_FORMAT_NODE_MAP;
		params.u.list = &param_lists[i];
		entries[i] = {string_node(filters[i].name), params};
		entry_lists[i] = {2, entries[i].data(), entry_keys};
		nodes[i].format = MPV_FORMAT_NODE_MAP;
		nodes[i].u.list = &entry_lists[i];
	}
	mpv_node_list list = {(int)count, nodes.data(), nullptr};
	mpv_node chain = {};
	chain.format = MPV_FORMAT_NODE_ARRAY;
	chain.u.list = &list;

	// Undone by mpv when the file ends
	const int error = mpv_set_property(m_mpv, "file-local-options/vf", MPV_FORMAT_NODE, &chain);
	if (error < 0) {
		obs_log(LOG_WARNING, "Could not convert the picture (%s): %s", description.c_str(),
			mpv_error_string(error));
		return false;
	}
	obs_log(LOG_INFO, "Converting the picture: %s", description.c_str());
	return true;
}

void ObsMpvSource::show_picture()
{
	{
		std::lock_guard<std::mutex> lock(m_render_mutex);
		if (!m_render_hold)
			return;
		m_render_hold = false;
		m_render_force = true;
	}
	m_render_cond.notify_one();
}

void ObsMpvSource::refresh_video_size()
{
	{
		std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
		if (!m_load_started)
			return;
	}
	// Display size, i.e. with the pixel aspect ratio and rotation applied
	int64_t width = 0, height = 0;
	if (mpv_get_property(m_mpv, "dwidth", MPV_FORMAT_INT64, &width) < 0 ||
	    mpv_get_property(m_mpv, "dheight", MPV_FORMAT_INT64, &height) < 0)
		return;
	struct obs_video_info ovi;
	if (m_picture_size != PictureSize::File && obs_get_video_info(&ovi)) {
		width = ovi.base_width;
		height = ovi.base_height;
	}
	width &= ~1LL;
	height &= ~1LL;
	if (width >= 2 && height >= 2)
		set_target_size((uint32_t)width, (uint32_t)height);
}

void ObsMpvSource::match_obs_fps(double fps)
{
	// Still images and broken headers report nonsense
	if (fps < 10.0 || fps > 240.0)
		return;

	struct obs_video_info ovi;
	if (!obs_get_video_info(&ovi))
		return;

	uint32_t num = (uint32_t)std::lround(fps * 1000.0), den = 1000;
	const double whole = std::round(fps);
	if (std::abs(fps - whole) < 0.005) {
		num = (uint32_t)whole;
		den = 1;
	} else if (std::abs(fps - std::ceil(fps) * 1000.0 / 1001.0) < 0.005) {
		num = (uint32_t)std::ceil(fps) * 1000;
		den = 1001;
	}
	if ((uint64_t)ovi.fps_num * den == (uint64_t)num * ovi.fps_den) {
		m_fps_change_blocked = false;
		return;
	}

	struct Task {
		obs_weak_source_t *source;
		uint32_t num, den;
	};
	auto task = new Task{obs_source_get_weak_source(m_source), num, den};
	obs_queue_task(
		OBS_TASK_UI,
		[](void *param) {
			std::unique_ptr<Task> task(static_cast<Task *>(param));
			struct obs_video_info info;
			int result = OBS_VIDEO_FAIL;
			if (obs_get_video_info(&info)) {
				info.fps_num = task->num;
				info.fps_den = task->den;
				result = obs_reset_video(&info);
			}
			if (result == OBS_VIDEO_SUCCESS)
				obs_log(LOG_INFO, "Changed OBS FPS to %u/%u", task->num, task->den);
			else
				obs_log(LOG_WARNING, "OBS refused to change FPS to %u/%u%s", task->num, task->den,
					result == OBS_VIDEO_CURRENTLY_ACTIVE ? " because an output is active" : "");

			obs_source_t *source = obs_weak_source_get_source(task->source);
			if (source) {
				auto self = static_cast<ObsMpvSource *>(obs_obj_get_data(source));
				if (self)
					self->m_fps_change_blocked = result != OBS_VIDEO_SUCCESS;
				obs_source_release(source);
			}
			obs_weak_source_release(task->source);
		},
		task, false);
}

/* ------------------------------------------------------------------------- */
/* Video                                                                     */

void ObsMpvSource::on_mpv_render_update(void *ctx)
{
	auto self = static_cast<ObsMpvSource *>(ctx);
	{
		std::lock_guard<std::mutex> lock(self->m_render_mutex);
		self->m_render_update = true;
	}
	self->m_render_cond.notify_one();
}

void ObsMpvSource::set_target_size(uint32_t width, uint32_t height)
{
	{
		std::lock_guard<std::mutex> lock(m_render_mutex);
		m_target_width = width;
		m_target_height = height;
	}
	m_render_cond.notify_one();
}

void ObsMpvSource::render_thread_func()
{
	os_set_thread_name("obs-mpv: render");

	std::vector<uint8_t> storage;
	uint32_t rendered_width = 0, rendered_height = 0;
	bool frame_pending = false;

	while (true) {
		uint32_t width, height;
		bool update, hold;
		{
			std::unique_lock<std::mutex> lock(m_render_mutex);
			m_render_cond.wait(lock, [&] {
				const bool resized = m_target_width != rendered_width ||
						     m_target_height != rendered_height;
				return m_render_stop || m_render_update || m_render_force ||
				       (m_target_width && (frame_pending || resized));
			});
			if (m_render_stop)
				return;
			update = m_render_update;
			m_render_update = false;
			if (m_render_force)
				rendered_width = rendered_height = 0;
			m_render_force = false;
			hold = m_render_hold;
			width = m_target_width;
			height = m_target_height;
		}

		if (update && (mpv_render_context_update(m_render_ctx) & MPV_RENDER_UPDATE_FRAME))
			frame_pending = true;
		if (!width) {
			rendered_width = rendered_height = 0;
			continue;
		}
		if (!frame_pending && width == rendered_width && height == rendered_height)
			continue;

		uint64_t generation;
		{
			std::lock_guard<std::mutex> lock(m_output_mutex);
			generation = m_output_generation;
		}

		// 64-byte alignment avoids slow paths in the mpv software renderer
		size_t stride = ((size_t)width * 4 + 63) & ~(size_t)63;
		storage.resize(stride * height + 64);
		uint8_t *pixels = storage.data() + (64 - (uintptr_t)storage.data() % 64) % 64;

		// The bars have to cover the sources below. Transparency of a file is
		// kept only when it is shown at its own size.
		const bool opaque = m_picture_size != PictureSize::File;
		int size[] = {(int)width, (int)height};
		mpv_render_param params[] = {
			{MPV_RENDER_PARAM_SW_SIZE, size},
			{MPV_RENDER_PARAM_SW_FORMAT, const_cast<char *>(opaque ? "bgr0" : "rgba")},
			{MPV_RENDER_PARAM_SW_STRIDE, &stride},
			{MPV_RENDER_PARAM_SW_POINTER, pixels},
			{MPV_RENDER_PARAM_INVALID, nullptr},
		};

		// Blocks until the frame is due, which is why this needs its own thread
		const int error = mpv_render_context_render(m_render_ctx, params);
		frame_pending = false;
		rendered_width = width;
		rendered_height = height;
		if (error < 0 || hold)
			continue;

		struct obs_source_frame frame = {};
		frame.data[0] = pixels;
		frame.linesize[0] = (uint32_t)stride;
		frame.width = width;
		frame.height = height;
		frame.format = opaque ? VIDEO_FORMAT_BGRX : VIDEO_FORMAT_RGBA;
		frame.timestamp = os_gettime_ns();

		std::lock_guard<std::mutex> lock(m_output_mutex);
		if (generation == m_output_generation && !m_output_covered) {
			m_width = width;
			m_height = height;
			obs_source_output_video(m_source, &frame);
		}
	}
}

/* ------------------------------------------------------------------------- */
/* Emergency still                                                           */

void ObsMpvSource::set_emergency(bool on)
{
	std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
	if (on == m_emergency)
		return;

	if (on) {
		prepare_emergency_picture();
		m_emergency_from_scene = m_play_state == PlayState::Scene;
		m_emergency_resume = is_playing() && !m_emergency_from_scene;
		m_emergency = true;
		if (!is_idle())
			set_paused(true);

		struct obs_source_frame frame = {};
		frame.data[0] = m_emergency_pixels.data();
		frame.linesize[0] = m_emergency_width * 4;
		frame.width = m_emergency_width;
		frame.height = m_emergency_height;
		frame.format = VIDEO_FORMAT_BGRX;
		frame.timestamp = os_gettime_ns();

		std::lock_guard<std::mutex> output_lock(m_output_mutex);
		m_output_covered = true;
		m_output_generation++;
		m_width = frame.width;
		m_height = frame.height;
		obs_source_output_video(m_source, &frame);
		if (!is_in_program())
			switch_program("");
	} else {
		m_emergency = false;
		const PlaylistItem *item = item_at(m_current_index);
		if (m_emergency_from_scene && item && item->is_scene())
			switch_program(item->scene_uuid); // The still stays for the transition
		else
			uncover_output();
		if (m_emergency_resume)
			set_paused(false);
	}
	obs_log(LOG_INFO, "Emergency still %s", on ? "on" : "off");
	m_revision++;
}

void ObsMpvSource::uncover_output()
{
	{
		std::lock_guard<std::mutex> output_lock(m_output_mutex);
		m_output_covered = false;
		m_output_generation++;
		if (is_idle())
			obs_source_output_video(m_source, nullptr);
	}
	{
		std::lock_guard<std::mutex> lock(m_render_mutex);
		m_render_force = true;
	}
	m_render_cond.notify_one();
}

// Phones save photos lying on the side and note in the EXIF data how to turn them.
// Returns the clockwise rotation in degrees.
static int photo_rotation(const std::string &path)
{
	std::vector<uint8_t> data(256 * 1024);
	FILE *file = os_fopen(path.c_str(), "rb");
	if (!file)
		return 0;
	data.resize(fread(data.data(), 1, data.size(), file));
	fclose(file);

	const size_t size = data.size();
	if (size < 4 || data[0] != 0xFF || data[1] != 0xD8)
		return 0; // Not a JPEG

	for (size_t pos = 2; pos + 4 <= size && data[pos] == 0xFF && data[pos + 1] != 0xDA;) {
		const size_t length = (size_t)data[pos + 2] << 8 | data[pos + 3];
		const size_t tiff = pos + 10, end = std::min(pos + 2 + length, size);
		if (data[pos + 1] != 0xE1 || tiff + 8 > end || memcmp(&data[pos + 4], "Exif\0", 6) != 0) {
			pos += 2 + length;
			continue;
		}
		const bool little = data[tiff] == 'I';
		auto read = [&](size_t at, size_t bytes) {
			size_t value = 0;
			for (size_t i = 0; i < bytes; i++)
				value |= (size_t)data[at + i] << 8 * (little ? i : bytes - 1 - i);
			return value;
		};
		const size_t directory = tiff + read(tiff + 4, 4);
		if (directory + 2 > end)
			return 0;
		const size_t count = read(directory, 2);
		for (size_t i = 0; i < count && directory + 2 + (i + 1) * 12 <= end; i++) {
			const size_t entry = directory + 2 + i * 12;
			if (read(entry, 2) == 0x0112) {
				const size_t orientation = read(entry + 8, 2);
				return orientation == 3 ? 180 : orientation == 6 ? 90 : orientation == 8 ? 270 : 0;
			}
		}
		return 0;
	}
	return 0;
}

// Turns a picture with 4 bytes per pixel clockwise
static std::vector<uint8_t> rotate_pixels(const uint8_t *in, uint32_t &width, uint32_t &height, int rotation)
{
	std::vector<uint8_t> out((size_t)width * height * 4);
	const bool swap = rotation != 180;
	const size_t out_width = swap ? height : width;
	for (size_t y = 0; y < height; y++) {
		for (size_t x = 0; x < width; x++) {
			const size_t to_x = rotation == 90 ? height - 1 - y : rotation == 270 ? y : width - 1 - x;
			const size_t to_y = rotation == 90 ? x : rotation == 270 ? width - 1 - x : height - 1 - y;
			memcpy(&out[(to_y * out_width + to_x) * 4], in + (y * width + x) * 4, 4);
		}
	}
	if (swap)
		std::swap(width, height);
	return out;
}

// Scales the picture into a black frame of the size of the canvas
void ObsMpvSource::prepare_emergency_picture()
{
	uint32_t width = 1920, height = 1080;
	struct obs_video_info ovi;
	if (obs_get_video_info(&ovi)) {
		width = ovi.base_width;
		height = ovi.base_height;
	}
	const std::string key = std::to_string(width) + "x" + std::to_string(height) + ":" + m_emergency_path;
	if (key == m_emergency_loaded)
		return;

	m_emergency_loaded = key;
	m_emergency_width = width;
	m_emergency_height = height;
	m_emergency_pixels.assign((size_t)width * height * 4, 0);
	if (m_emergency_path.empty())
		return;

	enum gs_color_format format = GS_UNKNOWN;
	uint32_t source_width = 0, source_height = 0;
	uint8_t *source = gs_create_texture_file_data(m_emergency_path.c_str(), &format, &source_width, &source_height);
	const bool swap = format == GS_RGBA;
	if (!source || !source_width || !source_height || (!swap && format != GS_BGRA && format != GS_BGRX)) {
		obs_log(LOG_WARNING, "Could not read the emergency still, using black");
		bfree(source);
		return;
	}

	const uint8_t *pixels = source;
	std::vector<uint8_t> rotated;
	if (const int rotation = photo_rotation(m_emergency_path)) {
		rotated = rotate_pixels(source, source_width, source_height, rotation);
		pixels = rotated.data();
	}

	const double scale = std::min((double)width / source_width, (double)height / source_height);
	const uint32_t fit_width = std::clamp((uint32_t)std::lround(source_width * scale), 1u, width);
	const uint32_t fit_height = std::clamp((uint32_t)std::lround(source_height * scale), 1u, height);
	const uint32_t left = (width - fit_width) / 2, top = (height - fit_height) / 2;
	// Averages the area a pixel covers; an enlarged picture is interpolated
	const double step = 1.0 / scale, reach = std::max(step, 1.0);

	struct Span {
		uint32_t first;
		std::vector<float> weights;
	};
	auto make_spans = [&](uint32_t count, uint32_t limit) {
		std::vector<Span> spans(count);
		for (uint32_t i = 0; i < count; i++) {
			const double center = (i + 0.5) * step - 0.5;
			const int64_t from = std::max<int64_t>((int64_t)std::ceil(center - reach), 0);
			const int64_t to = std::min<int64_t>((int64_t)std::floor(center + reach), (int64_t)limit - 1);
			spans[i].first = (uint32_t)std::min<int64_t>(from, (int64_t)limit - 1);
			float sum = 0.0f;
			for (int64_t p = spans[i].first; p <= std::max<int64_t>(to, spans[i].first); p++) {
				const float weight = (float)std::max(1.0 - std::abs((double)p - center) / reach, 1e-6);
				spans[i].weights.push_back(weight);
				sum += weight;
			}
			for (float &weight : spans[i].weights)
				weight /= sum;
		}
		return spans;
	};
	const std::vector<Span> columns = make_spans(fit_width, source_width);
	const std::vector<Span> rows = make_spans(fit_height, source_height);

	std::vector<float> line((size_t)source_width * 3);
	for (uint32_t y = 0; y < fit_height; y++) {
		std::fill(line.begin(), line.end(), 0.0f);
		for (size_t k = 0; k < rows[y].weights.size(); k++) {
			const uint8_t *in = pixels + ((size_t)rows[y].first + k) * source_width * 4;
			const float weight = rows[y].weights[k];
			for (size_t x = 0; x < source_width; x++) {
				// Transparent parts become black
				const float w = format == GS_BGRX ? weight : weight * (float)in[x * 4 + 3] / 255.0f;
				for (size_t c = 0; c < 3; c++)
					line[x * 3 + c] += w * (float)in[x * 4 + c];
			}
		}
		uint8_t *out = m_emergency_pixels.data() + (((size_t)top + y) * width + left) * 4;
		for (uint32_t x = 0; x < fit_width; x++) {
			float sum[3] = {};
			for (size_t k = 0; k < columns[x].weights.size(); k++) {
				for (size_t c = 0; c < 3; c++)
					sum[c] += columns[x].weights[k] * line[(columns[x].first + k) * 3 + c];
			}
			for (size_t c = 0; c < 3; c++)
				out[x * 4 + c] = (uint8_t)std::clamp(sum[swap ? 2 - c : c] + 0.5f, 0.0f, 255.0f);
		}
	}
	bfree(source);
}

/* ------------------------------------------------------------------------- */
/* Audio                                                                     */

#ifdef _WIN32

bool ObsMpvSource::open_audio_pipe()
{
	char path[128];
	snprintf(path, sizeof(path), "\\\\.\\pipe\\obs_mpv_audio_%lu_%p", GetCurrentProcessId(), (void *)this);
	m_pipe_path = path;
	for (void *&pipe : m_pipes) {
		pipe = CreateNamedPipeA(path, PIPE_ACCESS_INBOUND,
					PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_NOWAIT | PIPE_REJECT_REMOTE_CLIENTS,
					2, 65536, 65536, 0, nullptr);
		if (pipe == INVALID_HANDLE_VALUE) {
			obs_log(LOG_ERROR, "CreateNamedPipe failed: %lu", GetLastError());
			pipe = nullptr;
			close_audio_pipe();
			return false;
		}
		ConnectNamedPipe(pipe, nullptr); // Start listening
	}
	return true;
}

void ObsMpvSource::close_audio_pipe()
{
	for (void *&pipe : m_pipes) {
		if (pipe) {
			DisconnectNamedPipe(pipe);
			CloseHandle(pipe);
			pipe = nullptr;
		}
	}
}

#else

bool ObsMpvSource::open_audio_pipe()
{
	char path[128];
	snprintf(path, sizeof(path), "/tmp/obs_mpv_audio_%ld_%p", (long)getpid(), (void *)this);
	m_pipe_path = path;
	unlink(path); // Left over from a crash
	if (mkfifo(path, 0600) != 0) {
		obs_log(LOG_ERROR, "mkfifo failed: %s", strerror(errno));
		return false;
	}
	m_pipe_fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (m_pipe_fd < 0) {
		obs_log(LOG_ERROR, "Opening the audio pipe failed: %s", strerror(errno));
		unlink(path);
		return false;
	}
	return true;
}

void ObsMpvSource::close_audio_pipe()
{
	if (m_pipe_fd >= 0) {
		close(m_pipe_fd);
		m_pipe_fd = -1;
		unlink(m_pipe_path.c_str());
	}
}

#endif

void ObsMpvSource::audio_thread_func()
{
	os_set_thread_name("obs-mpv: audio");

	// Audio is handed to OBS slightly ahead of time
	constexpr uint64_t LEAD_NS = 100 * NS_PER_MS;
	// mpv writes to this output as fast as it can unless video paces it, so files
	// without video are paced by not reading. With video the limit must be well
	// above the burst mpv writes at the start: blocking mpv would stall the video.
	constexpr uint64_t MAX_QUEUE_NS = 300 * NS_PER_MS;
	constexpr uint64_t MAX_QUEUE_VIDEO_NS = 3 * NS_PER_SEC;

	PcmStream stream;
	std::vector<uint8_t> buffer(16384);
	std::vector<uint8_t> queue;
	size_t queue_pos = 0;
	uint64_t next_ts = 0; // OBS timestamp of the first queued sample, 0 = not anchored

	// Video follows the system clock and catches up after a stall of the disk or the
	// CPU, while audio continues later than before. Without a correction these offsets
	// add up during a film.
	constexpr int64_t TOLERANCE_NS = 8 * (int64_t)NS_PER_MS;
	constexpr int64_t JUMP_NS = 90 * (int64_t)NS_PER_MS; // OBS ignores timestamp changes below 70 ms
	constexpr size_t SLEW_DIVISOR = 200;                 // 0.5 %, not audible
	constexpr int64_t FIRST_SKIP_NS = 30 * (int64_t)NS_PER_MS;
	constexpr size_t WINDOW = 24, FIRST_WINDOW = 8; // Video frames
	uint64_t content_frames = 0;                    // Taken from the queue since the last flush
	std::vector<int64_t> video_clocks, audio_starts;
	int64_t audio_start = 0; // Lowest of audio_starts
	bool has_audio_start = false;
	bool checked = false;           // The start was compared with the first frames
	uint64_t start_sample_time = 0; // Last used value of m_av_start.time
	uint64_t last_sample_time = 0;
	int slew = 0;           // 1 = audio is late and plays faster, -1 = the opposite
	size_t slew_frames = 0; // Left to correct, video can end before the sound
	size_t drop_frames = 0;
	bool started = false;    // The start of the sound was aligned with the picture
	uint64_t wait_since = 0; // Start of the wait for that
	std::vector<float> resampled;

	auto audio_clock = [&]() -> int64_t {
		return (int64_t)next_ts - (int64_t)util_mul_div64(content_frames, NS_PER_SEC, stream.rate);
	};

	auto reset_clock = [&] {
		video_clocks.clear();
		audio_starts.clear();
		slew = 0;
		drop_frames = 0;
		content_frames = 0;
		has_audio_start = false;
		checked = false;
		started = false;
		wait_since = 0;
		m_audio_received = 0;
		m_audio_flushes++;
	};

	auto output = [&](size_t frames) {
		const uint8_t *data = queue.data() + queue_pos;
		size_t used = frames;
		if (slew && frames > 2 * SLEW_DIVISOR) {
			// Plays slightly more or less of the file than the time it takes
			frames -= frames / SLEW_DIVISOR + 1; // Interpolation needs one more
			used = slew > 0 ? frames + frames / SLEW_DIVISOR : frames - frames / SLEW_DIVISOR;
			const float *in = reinterpret_cast<const float *>(data);
			resampled.resize(frames * stream.channels);
			for (size_t i = 0; i < frames; i++) {
				const double position = (double)(i * used) / (double)frames;
				const size_t first = (size_t)position;
				const float mix = (float)(position - (double)first);
				for (size_t c = 0; c < stream.channels; c++) {
					const float a = in[first * stream.channels + c];
					const float b = in[(first + 1) * stream.channels + c];
					resampled[i * stream.channels + c] = a + (b - a) * mix;
				}
			}
			data = reinterpret_cast<const uint8_t *>(resampled.data());
			slew_frames -= std::min(slew_frames, frames / SLEW_DIVISOR);
			if (!slew_frames)
				slew = 0;
		}

		const enum speaker_layout speakers = get_speaker_layout(stream.channels);
		if (speakers != SPEAKERS_UNKNOWN) {
			struct obs_source_audio audio = {};
			audio.data[0] = data;
			audio.frames = (uint32_t)frames;
			audio.speakers = speakers;
			audio.format = AUDIO_FORMAT_FLOAT;
			audio.samples_per_sec = stream.rate;
			audio.timestamp = next_ts;
			obs_source_output_audio(m_source, &audio);
		}
		queue_pos += used * stream.channels * sizeof(float);
		content_frames += used;
		next_ts += util_mul_div64(frames, NS_PER_SEC, stream.rate);
	};

	auto queued_frames = [&]() -> size_t {
		return stream.channels ? (queue.size() - queue_pos) / (stream.channels * sizeof(float)) : 0;
	};

	auto clear_queue = [&] {
		queue.clear();
		queue_pos = 0;
	};

	// Skips a part of the file, now or as soon as mpv delivers it
	auto drop = [&] {
		const size_t frames = std::min(drop_frames, queued_frames());
		queue_pos += frames * stream.channels * sizeof(float);
		content_frames += frames;
		drop_frames -= frames;
	};

	auto ns_to_frames = [&](int64_t ns) {
		return (size_t)util_mul_div64((uint64_t)std::max<int64_t>(ns, 0), stream.rate, NS_PER_SEC);
	};

	auto percentile = [](std::vector<int64_t> values, size_t percent) {
		const auto it = values.begin() + (ptrdiff_t)(values.size() * percent / 100);
		std::nth_element(values.begin(), it, values.end());
		return *it;
	};

	// The value audio_clock() should have. Data still in the pipe makes some of the
	// measured starts of the sound too high, never too low.
	auto target_clock = [&] {
		return percentile(video_clocks, 50) + audio_start;
	};

	auto take_sample = [&]() -> bool {
		AvSample sample;
		{
			std::lock_guard<std::mutex> lock(m_av_mutex);
			sample = m_av;
		}
		if (sample.time == last_sample_time || sample.flushes != m_audio_flushes)
			return false;
		last_sample_time = sample.time;
		video_clocks.push_back(sample.video);
		audio_starts.push_back(sample.audio);
		return true;
	};

	auto follow_video = [&] {
		if (!m_paced_by_video || !next_ts || drop_frames || !take_sample() ||
		    video_clocks.size() < (checked ? WINDOW : FIRST_WINDOW))
			return;
		audio_start = *std::min_element(audio_starts.begin(), audio_starts.end());
		has_audio_start = true;
		// Skipping a little sound right after the start is not noticed
		const int64_t skip = checked ? JUMP_NS : FIRST_SKIP_NS;
		checked = true;
		const int64_t late = audio_clock() - target_clock();
		video_clocks.clear();
		audio_starts.clear();
		if (std::abs(late) > (int64_t)NS_PER_SEC) {
			slew = 0; // The file has just started again
		} else if (late > skip) {
			drop_frames = ns_to_frames(late);
			slew = 0;
		} else if (late < -JUMP_NS) {
			next_ts += (uint64_t)-late;
			slew = 0;
		} else if (std::abs(late) > TOLERANCE_NS) {
			slew = late > 0 ? 1 : -1;
			slew_frames = ns_to_frames(std::abs(late)) + 1;
		}
	};

	// Sound starts and continues after a pause together with the picture. mpv
	// delivers it earlier.
	auto align_start = [&](uint64_t now) {
		if (!wait_since)
			wait_since = now;
		AvSample first;
		{
			std::lock_guard<std::mutex> lock(m_av_mutex);
			first = m_av_start;
		}
		if (!m_paced_by_video || now - wait_since > 700 * NS_PER_MS) {
			started = true;
		} else if (!has_audio_start && first.flushes == m_audio_flushes && first.time != start_sample_time) {
			start_sample_time = first.time;
			next_ts = std::max((uint64_t)(first.video + first.audio), now);
			drop_frames = ns_to_frames((int64_t)now - first.video - first.audio);
			started = true;
		} else if (take_sample() && last_sample_time > wait_since) {
			const size_t count = video_clocks.size();
			// The first frames after a load or seek are not evenly spaced
			if (!has_audio_start &&
			    (count < 3 ||
			     std::abs(video_clocks[count - 1] - video_clocks[count - 2]) > 6 * (int64_t)NS_PER_MS))
				return;
			if (!has_audio_start)
				audio_start = *std::min_element(audio_starts.begin(), audio_starts.end());
			has_audio_start = true;
			const int64_t start = video_clocks.back() + audio_start +
					      (int64_t)util_mul_div64(content_frames, NS_PER_SEC, stream.rate);
			if (std::abs(start - (int64_t)now) < (int64_t)NS_PER_SEC) {
				next_ts = std::max((uint64_t)start, now);
				drop_frames = ns_to_frames((int64_t)now - start);
			}
			video_clocks.clear();
			audio_starts.clear();
			started = true;
		}
	};

#ifdef _WIN32
	int active = 0;
	auto read_pipe = [&]() -> size_t {
		DWORD bytes = 0;
		if (ReadFile(m_pipes[active], buffer.data(), (DWORD)buffer.size(), &bytes, nullptr))
			return bytes;
		if (GetLastError() == ERROR_BROKEN_PIPE) {
			// mpv closed its output; the other instance takes over
			DisconnectNamedPipe(m_pipes[active]);
			ConnectNamedPipe(m_pipes[active], nullptr);
			active ^= 1;
		} else if (GetLastError() == ERROR_PIPE_LISTENING) {
			// Windows picks the instance a client connects to
			DWORD available = 0;
			if (PeekNamedPipe(m_pipes[active ^ 1], nullptr, 0, nullptr, &available, nullptr) ||
			    GetLastError() == ERROR_BROKEN_PIPE)
				active ^= 1;
		}
		return 0;
	};
#else
	auto read_pipe = [&]() -> size_t {
		const ssize_t bytes = read(m_pipe_fd, buffer.data(), buffer.size());
		return bytes > 0 ? (size_t)bytes : 0;
	};
#endif

	while (!m_audio_stop) {
		if (m_audio_flush.exchange(false)) {
			clear_queue();
			next_ts = 0;
			reset_clock();
		}
		const bool discard = m_audio_discard;
		const bool paused = m_paused && !m_eof;
		if (discard) {
			clear_queue();
			next_ts = 0;
			reset_clock();
		}

		// Never stop reading while paused or discarding: mpv could be blocked in a
		// write and would not get to process the command that ends that state.
		const bool full = !discard && !paused && stream.rate &&
				  util_mul_div64(queued_frames(), NS_PER_SEC, stream.rate) >
					  (m_paced_by_video ? MAX_QUEUE_VIDEO_NS : MAX_QUEUE_NS);
		const size_t bytes = full ? 0 : read_pipe();
		if (bytes) {
			stream.feed(
				buffer.data(), bytes,
				[&](const uint8_t *data, size_t size) {
					if (discard)
						return;
					queue.insert(queue.end(), data, data + size);
					m_audio_rate = stream.rate;
					m_audio_received += size / (stream.channels * sizeof(float));
				},
				[&] {
					// Called with the new format; the old queue cannot be interpreted anymore
					clear_queue();
					reset_clock();
				});
		}

		const uint64_t now = os_gettime_ns();
		if (paused) {
			started = false;
			wait_since = 0;
			video_clocks.clear();
			audio_starts.clear();
			// Measured before the pause
			std::lock_guard<std::mutex> lock(m_av_mutex);
			start_sample_time = m_av_start.time;
			last_sample_time = m_av.time;
		} else if (!started && !discard && queued_frames()) {
			align_start(now);
		}
		if (!paused && !discard && started) {
			follow_video();
			if (drop_frames)
				drop();
			while (const size_t available = queued_frames()) {
				if (next_ts + LEAD_NS < now)
					next_ts = now; // First data, or mpv was paused or stalled
				if (next_ts > now + LEAD_NS)
					break;
				output(std::min<size_t>(available, 1024));
			}
		}
		if (queue_pos > 65536 || queue_pos == queue.size()) {
			queue.erase(queue.begin(), queue.begin() + (ptrdiff_t)queue_pos);
			queue_pos = 0;
		}

		if (!bytes) {
			if (!full && !queued_frames() && next_ts <= now)
				m_audio_drained = true;
#ifndef _WIN32
			// Data that is not read at once blocks mpv, including the video
			struct pollfd descriptor = {m_pipe_fd, POLLIN, 0};
			if (!full && poll(&descriptor, 1, 5) > 0 && (descriptor.revents & POLLIN))
				continue;
#endif
			std::this_thread::sleep_for(std::chrono::milliseconds(full ? 5 : 1));
		}
	}
}

/* ------------------------------------------------------------------------- */
/* Metadata probing                                                          */

void ObsMpvSource::queue_probe(const PlaylistItem &item)
{
	{
		std::lock_guard<std::mutex> lock(m_probe_mutex);
		m_probe_queue.push_back({item.uid, item.path});
	}
	m_probe_cond.notify_one();
}

void ObsMpvSource::read_tracks(mpv_handle *mpv, const std::string &ext_sub_path, FileMetadata &meta)
{
	mpv_node tracks;
	if (mpv_get_property(mpv, "track-list", MPV_FORMAT_NODE, &tracks) < 0)
		return;

	for (int i = 0; tracks.format == MPV_FORMAT_NODE_ARRAY && i < tracks.u.list->num; i++) {
		const mpv_node &track = tracks.u.list->values[i];
		const std::string type = map_string(track, "type");
		const std::string codec = map_string(track, "codec");
		const std::string lang = map_string(track, "lang");
		const std::string title = map_string(track, "title");
		const int id = (int)map_int(track, "id", -1);

		std::string name = lang;
		if (!title.empty())
			name += (name.empty() ? "" : " - ") + title;
		if (name.empty())
			name = "Track " + std::to_string(id);
		const MpvTrack entry = {id, name, map_flag(track, "selected")};

		if (type == "video" && meta.video_info.empty()) {
			const int64_t width = map_int(track, "demux-w"), height = map_int(track, "demux-h");
			meta.video_info = codec;
			if (width > 0)
				meta.video_info += " (" + std::to_string(width) + "x" + std::to_string(height) + ")";
			if (!map_flag(track, "albumart") && !map_flag(track, "image")) {
				meta.has_moving_video = true;
				meta.is_image = false;
				meta.fps = map_double(track, "demux-fps");
			} else {
				meta.is_image = !map_flag(track, "albumart") && meta.audio_tracks.empty();
			}
		} else if (type == "audio") {
			meta.is_image = false;
			if (meta.audio_tracks.empty()) {
				const int64_t rate = map_int(track, "demux-samplerate");
				meta.audio_channels = (int)map_int(track, "demux-channel-count");
				meta.audio_info = codec;
				if (rate > 0)
					meta.audio_info += " (" + std::to_string(rate) + "Hz)";
			}
			meta.audio_tracks.push_back(entry);
		} else if (type == "sub") {
			if (ext_sub_path.empty() || map_string(track, "external-filename") != ext_sub_path)
				meta.sub_tracks.push_back(entry);
		}
	}
	mpv_free_node_contents(&tracks);
}

bool ObsMpvSource::probe_file(mpv_handle *mpv, const std::string &path, FileMetadata &meta)
{
	mpv_node result = {};
	const int error =
		run_loadfile(path, {}, [&](mpv_node *command) { return mpv_command_node(mpv, command, &result); });
	const int64_t entry = error >= 0 ? map_int(result, "playlist_entry_id", -1) : -1;
	mpv_free_node_contents(&result);
	if (entry < 0)
		return false;

	// Events of the previous file can still be queued, so wait for ours
	bool started = false;
	const uint64_t deadline = os_gettime_ns() + 15 * NS_PER_SEC;
	while (!m_stopping && os_gettime_ns() < deadline) {
		const mpv_event *event = mpv_wait_event(mpv, 0.1);
		if (event->event_id == MPV_EVENT_SHUTDOWN)
			return false;
		if (event->event_id == MPV_EVENT_START_FILE) {
			started = static_cast<mpv_event_start_file *>(event->data)->playlist_entry_id == entry;
		} else if (event->event_id == MPV_EVENT_END_FILE) {
			if (static_cast<mpv_event_end_file *>(event->data)->playlist_entry_id == entry)
				return false;
		} else if (event->event_id == MPV_EVENT_FILE_LOADED && started) {
			mpv_get_property(mpv, "duration", MPV_FORMAT_DOUBLE, &meta.duration);
			read_tracks(mpv, "", meta);
			return true;
		}
	}
	return false;
}

void ObsMpvSource::probe_thread_func()
{
	os_set_thread_name("obs-mpv: probe");

	mpv_handle *mpv = nullptr;
	while (true) {
		ProbeRequest request;
		{
			std::unique_lock<std::mutex> lock(m_probe_mutex);
			if (m_probe_queue.empty() && mpv) {
				// Do not keep an idle player around
				lock.unlock();
				mpv_terminate_destroy(mpv);
				mpv = nullptr;
				lock.lock();
			}
			m_probe_cond.wait(lock, [&] { return m_stopping || !m_probe_queue.empty(); });
			if (m_stopping)
				break;
			request = m_probe_queue.front();
			m_probe_queue.pop_front();
		}

		if (!mpv) {
			mpv = mpv_create();
			if (!mpv)
				continue;
			mpv_set_option_string(mpv, "vo", "null");
			mpv_set_option_string(mpv, "ao", "null");
			mpv_set_option_string(mpv, "idle", "yes");
			mpv_set_option_string(mpv, "pause", "yes");
			if (mpv_initialize(mpv) < 0) {
				mpv_terminate_destroy(mpv);
				mpv = nullptr;
				continue;
			}
		}

		FileMetadata meta;
		const bool ok = probe_file(mpv, request.path, meta);

		std::lock_guard<std::recursive_mutex> lock(m_state_mutex);
		for (size_t i = 0; i < m_playlist.size(); i++) {
			PlaylistItem &item = m_playlist[i];
			if (item.uid != request.uid)
				continue;
			if (!ok) {
				if (!m_stopping)
					obs_log(LOG_WARNING, "Could not read metadata of playlist item %zu", i);
				break;
			}
			item.duration = meta.is_image ? 0.0 : meta.duration;
			item.is_image = meta.is_image;
			item.fps = meta.fps;
			item.audio_channels = meta.audio_channels;
			item.video_info = meta.video_info;
			item.audio_info = meta.audio_info;
			if (!is_active_item((int)i)) { // Otherwise the player knows better
				item.audio_tracks = meta.audio_tracks;
				item.sub_tracks = meta.sub_tracks;
			}
			break;
		}
		m_revision++;
	}
	if (mpv)
		mpv_terminate_destroy(mpv);
}
