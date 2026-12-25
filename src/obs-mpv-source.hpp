#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <obs-module.h>
#include <mpv/client.h>
#include <mpv/render.h>

// Threads owned by a source:
//   event  - the only consumer of mpv events; drives the playlist
//   render - the only caller of mpv_render_*; must never call the mpv client API
//   audio  - reads PCM from mpv's "pcm" audio output and hands it to OBS
//   probe  - reads metadata of playlist items with a separate mpv instance
//
// Everything reachable from OBS (UI, hotkeys, graphics thread) only uses the
// asynchronous mpv client API and cached state, so it never waits for mpv.
class ObsMpvSource {
public:
	ObsMpvSource(obs_source_t *source, obs_data_t *settings);
	~ObsMpvSource();
	ObsMpvSource(const ObsMpvSource &) = delete;
	ObsMpvSource &operator=(const ObsMpvSource &) = delete;

	struct MpvTrack {
		int id;
		std::string name;
		bool selected;
	};

	// Value of PlaylistItem::sub_track that selects PlaylistItem::ext_sub_path
	static constexpr int SUB_TRACK_NONE = -1;
	static constexpr int SUB_TRACK_EXTERNAL = 0;

	enum class ItemType { Auto, Still, Clip, Film, Scene };
	enum class EndAction {
		Auto,     // Hold a still, continue after anything else
		Continue, // Play the next item
		Hold,     // Keep the last picture until the operator plays the next item
		Loop,     // Only a result or an argument, stored as loop_count = -1
	};

	struct PlaylistItem {
		uint64_t uid = 0; // Identifies the item across reordering
		std::string path;
		std::string name;
		double duration = 0.0;

		// An OBS scene instead of a file: the program is switched to it
		std::string scene_uuid;
		bool is_scene() const { return !scene_uuid.empty(); }

		// Per-item settings
		double volume = 100.0;
		int audio_track = 1;
		int sub_track = SUB_TRACK_NONE;
		double sub_delay = 0.0; // Added to the delay for all files, positive = later
		std::string ext_sub_path;

		// Total number of plays: 0 or 1 = once, N = N times, -1 = forever
		int loop_count = 0;

		ItemType type = ItemType::Auto;
		EndAction end_action = EndAction::Auto;
		double still_seconds = 10.0; // Of a still or a scene that continues by itself

		// With Auto resolved
		ItemType shown_type() const;
		EndAction shown_end_action() const;

		bool fade_in_enabled = false;
		double fade_in = 0.0;
		bool fade_out_enabled = false;
		double fade_out = 0.0;

		// Metadata
		std::vector<MpvTrack> audio_tracks;
		std::vector<MpvTrack> sub_tracks; // Without the ext_sub_path track
		double fps = 0.0;
		int audio_channels = 0;
		std::string video_info;
		std::string audio_info;
		bool is_image = false;
	};

	struct SubStyle {
		std::string font = "Arial";
		std::string color = "#FFFFFF";
		std::string shadow_color = "#000000";
		int font_size = 55;
		int shadow_offset = 2;
	};
	void set_sub_style(const SubStyle &style);
	SubStyle get_sub_style() const;

	// Transport
	void play();
	void pause();
	void stop();
	void seek(double seconds);

	// Cached state, safe and cheap from any thread
	double get_time_pos() const;
	double get_duration() const;
	double get_time_remaining() const;
	double get_playlist_time_remaining() const;
	bool is_playing() const;
	bool is_paused() const;
	bool is_idle() const;
	enum obs_media_state get_state() const;

	// Playlist
	void playlist_add_multiple(const std::vector<std::string> &paths);
	void playlist_add_scene(const std::string &name, const std::string &uuid);
	void playlist_remove(int index);
	void playlist_move(int from, int to);
	// With take, the program is switched to the scene with this source if needed
	void playlist_play(int index, double fade_in_override = 0.0, bool take = false);
	// The operator's "play next". Ignores accidental double presses, and has to be
	// repeated to leave a film that is still running (returns false until then).
	bool go(double fade_in_override = 0.0);
	bool is_go_unconfirmed() const;
	void toggle_pause();
	void move_cue(int step);
	void playlist_restart_with_fade(double fade_sec);
	void playlist_next(double fade_in_override = 0.0);
	// The item playlist_next() and the end of the current item go to, -1 = none
	int get_next_index() const;
	void playlist_cue(int index); // Chooses the next item without playing it
	bool is_cued() const;         // True if the next item was chosen by playlist_cue()
	void playlist_previous();
	int playlist_count() const;
	int get_current_index() const;
	std::vector<PlaylistItem> playlist_snapshot() const;
	bool playlist_get_item(int index, PlaylistItem &out) const;
	// Changes whenever the playlist, its metadata or the current item changes
	uint64_t get_revision() const { return m_revision; }

	// Per-item settings; applied to playback right away only for the current item
	void item_set_volume(int index, double volume);
	void item_set_audio_track(int index, int track);
	void item_set_sub_track(int index, int track);
	void item_set_sub_delay(int index, double seconds);
	void item_set_external_sub(int index, const std::string &path);
	void item_set_loop_count(int index, int count);
	void item_set_type(int index, ItemType type);
	void item_set_end_action(int index, EndAction action);
	void item_set_still_seconds(int index, double seconds);
	void item_set_fade_in(int index, bool enabled, double seconds);
	void item_set_fade_out(int index, bool enabled, double seconds);

	// Pauses playback and covers it with the emergency still (black if none is set)
	void set_emergency(bool on);
	bool is_emergency() const { return m_emergency; }

	bool is_scene_item() const; // The current item is an OBS scene
	bool is_in_program() const { return obs_source_active(m_source); }

	// True if OBS refused the last automatic FPS change (e.g. while streaming)
	bool is_fps_change_blocked() const { return m_fps_change_blocked; }

	static struct obs_source_info make_source_info();

private:
	enum class PlayState { Stopped, Opening, Loaded, Ended, Scene };

	struct FileMetadata {
		double duration = 0.0;
		double fps = 0.0;
		bool has_moving_video = false;
		bool is_image = false;
		int audio_channels = 0;
		std::string video_info;
		std::string audio_info;
		std::vector<MpvTrack> audio_tracks;
		std::vector<MpvTrack> sub_tracks;
	};

	obs_source_t *m_source;
	mpv_handle *m_mpv = nullptr;
	mpv_render_context *m_render_ctx = nullptr;
	std::atomic<bool> m_stopping{false};

	// Playlist and playback state
	mutable std::recursive_mutex m_state_mutex;
	std::vector<PlaylistItem> m_playlist;
	int m_current_index = -1;
	uint64_t m_next_uid = 1;
	uint64_t m_go_time = 0;                       // Of the last accepted go()
	uint64_t m_go_confirm_until = 0;              // go() leaves a running film until then
	uint64_t m_scene_deadline = 0;                // End of a timed scene, 0 = none
	bool m_take_pending = false;                  // Switch the program when the file starts
	std::atomic<bool> m_ignore_activation{false}; // Caused by the plugin itself
	std::string m_home_scene;                     // UUID of the scene to return to, UI thread only
	void switch_program(const std::string &scene_uuid);
	void play_scene_item(const PlaylistItem &item);
	uint64_t m_cued_uid = 0; // 0 = nothing cued, continue in playlist order
	PlayState m_play_state = PlayState::Stopped;
	SubStyle m_sub_style;
	uint64_t m_load_id = 0;      // Bumped by every load/stop request
	int64_t m_load_entry = -1;   // mpv playlist entry of the last accepted load
	bool m_load_started = false; // START_FILE seen for m_load_entry
	bool m_auto_obs_fps = false;
	bool m_restart_on_activate = false;
	bool m_play_on_activate = true;
	bool m_pause_on_deactivate = true;
	bool m_downmix_to_stereo = false;
	bool m_hwdec = false;

	// How files of different resolutions share the source
	enum class PictureSize {
		Fit,  // Always the size of the OBS canvas, whole picture with black bars
		Fill, // Always the size of the OBS canvas, picture cropped to fill it
		File, // Size of the current file
	};
	std::atomic<PictureSize> m_picture_size{PictureSize::Fit};
	std::atomic<uint64_t> m_revision{1};
	std::atomic<bool> m_fps_change_blocked{false};

	// Mirrors of mpv properties, written by the event thread
	std::atomic<double> m_time_pos{0.0};
	std::atomic<double> m_duration{0.0};
	std::atomic<bool> m_paused{false};

	// Measured for every video frame, the audio thread keeps its clock in step with it
	struct AvSample {
		uint64_t time = 0;    // Of the measurement
		int64_t video = 0;    // Time at which position 0 of the file would have been shown
		int64_t audio = 0;    // Position in the file of the first sample received after a flush
		uint32_t flushes = 0; // The value of m_audio_flushes that "audio" belongs to
	};
	int64_t display_delay() const;
	void measure_av(double position);
	double m_last_position = 0.0; // Event thread only
	double m_frame_interval = 0.04;
	std::mutex m_av_mutex;
	AvSample m_av;
	AvSample m_av_start;                       // At the start of playback after a load or seek
	std::atomic<bool> m_video_started{false};  // Playback goes on after a load or seek
	std::atomic<uint64_t> m_audio_received{0}; // Frames since the last flush
	std::atomic<uint32_t> m_audio_rate{0};
	std::atomic<uint32_t> m_audio_flushes{0};
	bool m_pause_wanted = false; // Pressed while the file was opening
	double m_sub_delay = 0.0;    // For all files
	std::atomic<bool> m_eof{false};

	std::thread m_event_thread;
	void event_thread_func();
	void handle_event(const mpv_event *event);
	void handle_file_loaded();
	void refresh_tracks();
	void refresh_video_size();
	void refresh_filters(bool started);
	bool insert_filters(const std::string &gamma, int rotation);
	void show_picture();
	void apply_picture_size(obs_data_t *settings);
	void apply_quality(obs_data_t *settings);
	void advance_after_end();

	// Video
	std::thread m_render_thread;
	std::mutex m_render_mutex;
	std::condition_variable m_render_cond;
	bool m_render_update = false;
	bool m_render_stop = false;
	uint32_t m_target_width = 0; // 0 = size of the current file not known yet
	uint32_t m_target_height = 0;
	bool m_render_force = false;              // Render the current frame again
	bool m_render_hold = false;               // Do not show the picture before its filters are known
	bool m_filters_checked = false;           // Event thread only, like the next four
	uint64_t m_filter_deadline = 0;           // Until when to wait for the filtered picture, 0 = not waiting
	uint64_t m_filter_nudge = 0;              // When to ask for the picture of a still again
	std::string m_filters;                    // What the current file needs
	bool m_hdr_failed = false;                // Show the current file without conversion
	std::atomic<bool> m_refit_filters{false}; // The wanted size has changed
	std::mutex m_output_mutex;
	uint64_t m_output_generation = 0;
	bool m_output_covered = false; // The emergency still is shown

	// Emergency still
	std::atomic<bool> m_emergency{false};
	bool m_emergency_resume = false;
	bool m_emergency_from_scene = false;
	std::string m_emergency_path;
	std::string m_emergency_loaded; // Path and size that m_emergency_pixels were made for
	std::vector<uint8_t> m_emergency_pixels;
	uint32_t m_emergency_width = 0, m_emergency_height = 0;
	void prepare_emergency_picture();
	void uncover_output();
	std::atomic<uint32_t> m_width{0};
	std::atomic<uint32_t> m_height{0};
	void render_thread_func();
	void set_target_size(uint32_t width, uint32_t height);
	static void on_mpv_render_update(void *ctx);

	// Audio
	std::thread m_audio_thread;
	std::atomic<bool> m_audio_stop{false};
	std::atomic<bool> m_audio_discard{false}; // Drop PCM that belongs to an abandoned position
	std::atomic<bool> m_audio_flush{false};
	std::atomic<bool> m_audio_drained{true};
	std::atomic<bool> m_paced_by_video{true};
	std::string m_pipe_path;
#ifdef _WIN32
	// Two instances, so one always listens while mpv reopens its audio output
	void *m_pipes[2] = {nullptr, nullptr};
#else
	int m_pipe_fd = -1;
#endif
	bool open_audio_pipe();
	void close_audio_pipe();
	void audio_thread_func();

	// Metadata probing
	struct ProbeRequest {
		uint64_t uid;
		std::string path;
	};
	std::thread m_probe_thread;
	std::mutex m_probe_mutex;
	std::condition_variable m_probe_cond;
	std::deque<ProbeRequest> m_probe_queue;
	void probe_thread_func();
	bool probe_file(mpv_handle *mpv, const std::string &path, FileMetadata &meta);
	void queue_probe(const PlaylistItem &item);
	static void read_tracks(mpv_handle *mpv, const std::string &ext_sub_path, FileMetadata &meta);

	// Hotkeys
	obs_hotkey_id m_hotkey_play = OBS_INVALID_HOTKEY_ID;
	obs_hotkey_id m_hotkey_pause = OBS_INVALID_HOTKEY_ID;
	obs_hotkey_id m_hotkey_stop = OBS_INVALID_HOTKEY_ID;
	obs_hotkey_id m_hotkey_next = OBS_INVALID_HOTKEY_ID;
	obs_hotkey_id m_hotkey_prev = OBS_INVALID_HOTKEY_ID;
	obs_hotkey_id m_hotkey_emergency = OBS_INVALID_HOTKEY_ID;
	obs_hotkey_id m_hotkey_toggle = OBS_INVALID_HOTKEY_ID;
	obs_hotkey_id m_hotkey_cue_up = OBS_INVALID_HOTKEY_ID;
	obs_hotkey_id m_hotkey_cue_down = OBS_INVALID_HOTKEY_ID;
	obs_hotkey_id m_hotkey_restart = OBS_INVALID_HOTKEY_ID;
	obs_hotkey_id m_hotkey_volume_up = OBS_INVALID_HOTKEY_ID;
	obs_hotkey_id m_hotkey_volume_down = OBS_INVALID_HOTKEY_ID;
	void change_volume(double step);
	static void on_hotkey(void *data, obs_hotkey_id id, obs_hotkey_t *key, bool pressed);

	bool init_mpv();
	void set_property(const char *name, const char *value);
	void set_property(const char *name, double value);
	void set_paused(bool paused);
	void apply_external_sub(const std::string &path);
	void apply_sub_track(const PlaylistItem &item);
	void apply_sub_adjustments(obs_data_t *settings);
	void match_obs_fps(double fps);
	PlaylistItem *item_at(int index);
	bool is_active_item(int index) const;

	void save_playlist(obs_data_t *settings);
	void load_playlist(obs_data_t *settings);
	void on_activate();
	void on_deactivate();
	void update(obs_data_t *settings);
	static void get_defaults(obs_data_t *settings);
	static obs_properties_t *get_properties(void *data);
};
