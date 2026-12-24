// The own sound of one source as a second track: the source's sound is caught after its filters and given to an own
// audio_t, from which an AAC encoder reads. It exists only while the source records.
#pragma once

#include <memory>

#include <obs.h>

namespace ntjc {

class OwnSound {
public:
	// nullptr when the source has no sound of its own.
	static std::unique_ptr<OwnSound> create(obs_source_t *source);
	virtual ~OwnSound() = default; // the encoder that reads from audio() must be released before
	virtual audio_t *audio() = 0;
	virtual uint64_t underruns() const = 0;
	// Stops listening to the source and lets go of it. The audio_t goes on giving silence; the destructor still works.
	virtual void release_source() = 0;
};

// The main mix of OBS on an audio_t of its own, for track 1 of every file. Create it before the encoders, release the
// encoders first.
class MainFeed {
public:
	static std::unique_ptr<MainFeed> create();
	virtual ~MainFeed() = default;
	virtual audio_t *audio() = 0;
	virtual bool overflowed() const = 0; // data was lost: the tracks would be out of step
	// Stops taking sound from OBS. The audio_t stays open and gives nothing. For a feed that must outlive the program:
	// an AAC encoder of a file that did not finish is still connected to it, and closing it under that encoder is a
	// use of freed memory inside OBS (audio_output_close does not disconnect anybody).
	virtual void detach() = 0;
};

} // namespace ntjc
