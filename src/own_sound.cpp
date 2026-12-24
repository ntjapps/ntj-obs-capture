#include "own_sound.hpp"

#include "sound_window.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

#include <media-io/audio-io.h>
#include <util/platform.h>

namespace ntjc {

namespace {

// The source delivers sound when it likes; the audio_t asks for 1024 frames at a steady pace. SoundWindow (see there)
// puts the sound on a fixed time line that runs a little behind the clock, so that the track lines up with the video and
// with track 1 and never falls further behind.
class Impl : public OwnSound {
public:
	~Impl() override
	{
		release_source();
		if (audio_)
			audio_output_close(audio_);
	}

	bool init(obs_source_t *src)
	{
		obs_audio_info oai = {};
		if (!obs_get_audio_info(&oai))
			return false;
		rate_ = oai.samples_per_sec;
		channels_ = get_audio_channels(oai.speakers);
		if (!rate_ || !channels_ || channels_ > MAX_AUDIO_CHANNELS)
			return false;
		win_.reset(new SoundWindow(rate_, channels_, rate_)); // one second

		audio_output_info info = {};
		info.name = "ntj-capture sound";
		info.samples_per_sec = rate_;
		info.format = AUDIO_FORMAT_FLOAT_PLANAR;
		info.speakers = oai.speakers;
		info.input_callback = pull;
		info.input_param = this;
		if (audio_output_open(&audio_, &info) != AUDIO_OUTPUT_SUCCESS)
			return false;
		src_ = src;
		// the first slot lies behind the clock by this much: sound that arrives that late still finds its place
		const uint64_t lag = win_->frames_to_ns(kLagBlocks * AUDIO_OUTPUT_FRAMES);
		const uint64_t now = os_gettime_ns();
		t0_ns_ = now > lag ? now - lag : 0;
		obs_source_add_audio_capture_callback(src_, capture, this);
		return true;
	}

	audio_t *audio() override { return audio_; }
	uint64_t underruns() const override { return underruns_; }
	void release_source() override
	{
		if (src_) {
			obs_source_remove_audio_capture_callback(src_, capture, this);
			src_ = nullptr;
		}
	}

private:
	static constexpr uint64_t kLagBlocks = 5;

	static void capture(void *param, obs_source_t *, const audio_data *audio, bool muted)
	{
		auto *self = (Impl *)param;
		if (!audio || !audio->frames)
			return;
		const float *planes[MAX_AUDIO_CHANNELS] = {};
		for (uint32_t c = 0; c < self->channels_; c++)
			planes[c] = (const float *)audio->data[c];
		uint64_t end = os_gettime_ns();
		uint64_t dur = self->win_->frames_to_ns(audio->frames);
		uint64_t start = end > dur ? end - dur : 0;
		std::lock_guard<std::mutex> lk(self->mx_);
		self->win_->push(planes, audio->frames, start, muted);
	}

	static bool pull(void *param, uint64_t, uint64_t, uint64_t *new_ts, uint32_t, audio_output_data *mixes)
	{
		auto *self = (Impl *)param;
		const size_t chunk = AUDIO_OUTPUT_FRAMES;
		float *out[MAX_AUDIO_CHANNELS] = {};
		for (uint32_t c = 0; c < self->channels_; c++)
			out[c] = mixes[0].data[c];
		std::lock_guard<std::mutex> lk(self->mx_);
		const uint64_t slot = self->t0_ns_ + self->win_->frames_to_ns(self->slots_ * chunk);
		self->slots_++;
		size_t real = self->win_->pull(out, chunk, slot);
		if (real > 0)
			self->seen_ = true;
		else if (self->seen_)
			self->underruns_++;
		*new_ts = slot;
		return true;
	}

	obs_source_t *src_ = nullptr;
	audio_t *audio_ = nullptr;
	uint32_t rate_ = 0, channels_ = 0;
	std::mutex mx_;
	std::unique_ptr<SoundWindow> win_;
	uint64_t t0_ns_ = 0, slots_ = 0;
	bool seen_ = false;
	std::atomic<uint64_t> underruns_{0};
};

// Track 1: the main mix of OBS, taken through a raw callback and given to an own audio_t, so that the AAC encoders of
// the files run on a thread of ours and not on OBS's audio thread (which would also close the files). Every tick gets
// exactly 1024 frames with their own time stamp: nothing is added and nothing is dropped, because AAC counts samples.
class MainImpl : public MainFeed {
public:
	~MainImpl() override
	{
		if (attached_)
			obs_remove_raw_audio_callback(0, raw, this);
		if (audio_)
			audio_output_close(audio_);
	}

	bool init()
	{
		obs_audio_info oai = {};
		if (!obs_get_audio_info(&oai))
			return false;
		rate_ = oai.samples_per_sec;
		channels_ = get_audio_channels(oai.speakers);
		if (!rate_ || !channels_ || channels_ > MAX_AUDIO_CHANNELS)
			return false;
		cap_ = (size_t)rate_ * 8; // eight seconds: after a stall of OBS's audio thread the data comes in a burst
		for (uint32_t c = 0; c < channels_; c++)
			buf_[c].assign(cap_, 0.0f);

		audio_output_info info = {};
		info.name = "ntj-capture main sound";
		info.samples_per_sec = rate_;
		info.format = AUDIO_FORMAT_FLOAT_PLANAR;
		info.speakers = oai.speakers;
		info.input_callback = pull;
		info.input_param = this;
		if (audio_output_open(&audio_, &info) != AUDIO_OUTPUT_SUCCESS)
			return false;
		obs_add_raw_audio_callback(0, nullptr, raw, this);
		attached_ = true;
		return true;
	}

	audio_t *audio() override { return audio_; }
	bool overflowed() const override { return overflow_; }
	void detach() override
	{
		if (attached_) {
			obs_remove_raw_audio_callback(0, raw, this);
			attached_ = false;
		}
	}

private:
	static void raw(void *param, size_t, audio_data *data)
	{
		auto *self = (MainImpl *)param;
		if (!data || !data->frames)
			return;
		std::lock_guard<std::mutex> lk(self->mx_);
		if (self->fill_ + data->frames > self->cap_) {
			self->overflow_ = true;
			return;
		}
		if (self->fill_ == 0)
			self->head_ts_ = data->timestamp;
		for (uint32_t c = 0; c < self->channels_; c++) {
			const float *in = (const float *)data->data[c];
			size_t pos = (self->rd_ + self->fill_) % self->cap_;
			for (uint32_t i = 0; i < data->frames; i++) {
				self->buf_[c][pos] = in ? in[i] : 0.0f;
				pos = pos + 1 == self->cap_ ? 0 : pos + 1;
			}
		}
		self->fill_ += data->frames;
	}

	static bool pull(void *param, uint64_t, uint64_t, uint64_t *new_ts, uint32_t, audio_output_data *mixes)
	{
		auto *self = (MainImpl *)param;
		const size_t chunk = AUDIO_OUTPUT_FRAMES;
		std::lock_guard<std::mutex> lk(self->mx_);
		if (self->fill_ < chunk)
			return false;
		for (uint32_t c = 0; c < self->channels_; c++)
			for (size_t i = 0; i < chunk; i++)
				mixes[0].data[c][i] = self->buf_[c][(self->rd_ + i) % self->cap_];
		*new_ts = self->head_ts_;
		self->rd_ = (self->rd_ + chunk) % self->cap_;
		self->fill_ -= chunk;
		self->head_ts_ += (uint64_t)chunk * 1000000000ULL / self->rate_;
		return true;
	}

	audio_t *audio_ = nullptr;
	bool attached_ = false;
	std::atomic<bool> overflow_{false};
	uint32_t rate_ = 0, channels_ = 0;
	std::mutex mx_;
	std::vector<float> buf_[MAX_AUDIO_CHANNELS];
	size_t cap_ = 0, rd_ = 0, fill_ = 0;
	uint64_t head_ts_ = 0;
};

} // namespace

std::unique_ptr<MainFeed> MainFeed::create()
{
	auto s = std::make_unique<MainImpl>();
	if (!s->init())
		return nullptr;
	return s;
}

std::unique_ptr<OwnSound> OwnSound::create(obs_source_t *source)
{
	if (!source || !(obs_source_get_output_flags(source) & OBS_SOURCE_AUDIO))
		return nullptr;
	auto s = std::make_unique<Impl>();
	if (!s->init(source))
		return nullptr;
	return s;
}

} // namespace ntjc
