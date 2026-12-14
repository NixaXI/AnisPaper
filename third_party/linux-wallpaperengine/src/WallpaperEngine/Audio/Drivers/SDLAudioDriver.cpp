#include "SDLAudioDriver.h"
#include "WallpaperEngine/Logging/Log.h"

#define SDL_AUDIO_BUFFER_SIZE 4096
#define MAX_AUDIO_FRAME_SIZE 192000

using namespace WallpaperEngine::Audio;
using namespace WallpaperEngine::Audio::Drivers;

void audio_callback (void* userdata, uint8_t* streamData, int length) {
    auto* driver = static_cast<SDLAudioDriver*> (userdata);

    memset (streamData, 0, length);

    // if audio is playing do not do anything here!
    if (driver->getAudioDetector ().anythingPlaying ()) {
	return;
    }

    SDL_LockMutex (driver->getStreamMutex ());

    for (const auto& buffer : driver->getStreams () | std::views::values) {
	uint8_t* streamDataPointer = streamData;
	int streamLength = length;

	// sound is not initialized or stopped and is not in loop mode
	// ignore mixing it in
	if (!buffer->stream->isInitialized ()) {
	    continue;
	}

	// check if queue is empty and signal the read thread
	if (buffer->stream->isQueueEmpty ()) {
	    SDL_CondSignal (buffer->stream->getWaitCondition ());
	    continue;
	}

	while (streamLength > 0 && driver->getApplicationContext ().state.general.keepRunning) {
	    if (buffer->audio_buf_index >= buffer->audio_buf_size) {
		// get more data to fill the buffer
		int audio_size = buffer->stream->decodeFrame (buffer->audio_buf, sizeof (buffer->audio_buf));

		if (audio_size < 0) {
		    // fallback for errors, silence
		    buffer->audio_buf_size = 1024;
		    memset (buffer->audio_buf, 0, buffer->audio_buf_size);
		} else {
		    buffer->audio_buf_size = audio_size;
		}

		buffer->audio_buf_index = 0;
	    }

	    int len1 = buffer->audio_buf_size - buffer->audio_buf_index;

	    if (len1 > streamLength) {
		len1 = streamLength;
	    }

	    // mix the audio
	    SDL_MixAudioFormat (
		streamDataPointer, &buffer->audio_buf[buffer->audio_buf_index], driver->getSpec ().format, len1,
		driver->getApplicationContext ().state.audio.volume
	    );

	    streamLength -= len1;
	    streamDataPointer += len1;
	    buffer->audio_buf_index += len1;
	}
    }

    // TODO: DO WE NEED TO ALSO LOCK WHILE THE AUDIO IS PLAYING? OR SOMEHOW WAIT UNTIL THE STREAM IS NOT IN USE ANYMORE?
    SDL_UnlockMutex (driver->getStreamMutex ());
}

SDLAudioDriver::SDLAudioDriver (
    Application::ApplicationContext& applicationContext, Detectors::AudioPlayingDetector& detector,
    Recorders::PlaybackRecorder& recorder
) : AudioDriver (applicationContext, detector, recorder), m_audioSpec () {
    this->m_streamListMutex = SDL_CreateMutex ();

    // Default output format advertised to AudioStream resamplers even while
    // the SDL audio device is closed (muted, paused, or silent scenes).
    this->m_audioSpec.freq = 48000;
    this->m_audioSpec.format = AUDIO_F32;
    this->m_audioSpec.channels = 2;
    this->m_audioSpec.samples = SDL_AUDIO_BUFFER_SIZE;
}

SDLAudioDriver::~SDLAudioDriver () {
    this->closeDevice ();

    if (this->m_streamListMutex != nullptr) {
	SDL_DestroyMutex (this->m_streamListMutex);
	this->m_streamListMutex = nullptr;
    }
}

void SDLAudioDriver::openDevice () {
    if (this->m_initialized || this->m_openFailed) {
	return;
    }

    if (SDL_InitSubSystem (SDL_INIT_AUDIO) < 0) {
	sLog.error ("Cannot initialize SDL audio system, SDL_GetError: ", SDL_GetError ());
	sLog.error ("Continuing without audio support");
	this->m_openFailed = true;
	return;
    }

    const SDL_AudioSpec requestedSpec = { .freq = 48000,
					  .format = AUDIO_F32,
					  .channels = 2,
					  .samples = SDL_AUDIO_BUFFER_SIZE,
					  .callback = audio_callback,
					  .userdata = this };

    SDL_AudioSpec obtainedSpec {};
    // Keep allowed_changes = 0 so SDL adapts to the fixed 48kHz F32 stereo spec
    // already configured in existing AudioStream resamplers on lazy open.
    this->m_deviceID = SDL_OpenAudioDevice (nullptr, false, &requestedSpec, &obtainedSpec, 0);

    if (this->m_deviceID == 0) {
	sLog.error ("SDL_OpenAudioDevice: ", SDL_GetError ());
	SDL_QuitSubSystem (SDL_INIT_AUDIO);
	this->m_openFailed = true;
	return;
    }

    this->m_audioSpec = obtainedSpec;
    SDL_PauseAudioDevice (this->m_deviceID, 0);
    this->m_initialized = true;
}

void SDLAudioDriver::closeDevice () {
    if (!this->m_initialized) {
	return;
    }

    if (this->m_deviceID != 0) {
	SDL_CloseAudioDevice (this->m_deviceID);
	this->m_deviceID = 0;
    }

    SDL_QuitSubSystem (SDL_INIT_AUDIO);
    this->m_initialized = false;
}

void SDLAudioDriver::syncDeviceState () {
    bool hasStreams = false;
    if (this->m_streamListMutex != nullptr) {
	SDL_LockMutex (this->m_streamListMutex);
	hasStreams = !this->m_streams.empty ();
	SDL_UnlockMutex (this->m_streamListMutex);
    } else {
	hasStreams = !this->m_streams.empty ();
    }

    const auto& audioState = this->getApplicationContext ().state.audio;
    const bool wantOpen = !this->m_paused && audioState.enabled && audioState.volume > 0 && hasStreams;

    if (wantOpen) {
	this->openDevice ();
    } else {
	this->m_openFailed = false;
	this->closeDevice ();
    }
}

void SDLAudioDriver::update () {
    AudioDriver::update ();
    this->syncDeviceState ();
}

void SDLAudioDriver::setPause (bool paused) {
    if (this->m_paused == paused) {
	return;
    }
    this->m_paused = paused;
    this->syncDeviceState ();
}

int SDLAudioDriver::addStream (AudioStream* stream) {
    const int newStreamId = this->m_lastStreamID;
    this->m_lastStreamID++;

    if (this->m_streamListMutex != nullptr) {
	SDL_LockMutex (this->m_streamListMutex);
    }

    this->m_streams.insert_or_assign (newStreamId, new SDLAudioBuffer { stream });

    if (this->m_streamListMutex != nullptr) {
	SDL_UnlockMutex (this->m_streamListMutex);
    }

    this->syncDeviceState ();
    return newStreamId;
}

void SDLAudioDriver::removeStream (int streamId) {
    if (this->m_streamListMutex != nullptr) {
	SDL_LockMutex (this->m_streamListMutex);
    }

    this->m_streams.erase (streamId);

    if (this->m_streamListMutex != nullptr) {
	SDL_UnlockMutex (this->m_streamListMutex);
    }

    this->syncDeviceState ();
}

const std::map<int, SDLAudioBuffer*>& SDLAudioDriver::getStreams () { return this->m_streams; }

AVSampleFormat SDLAudioDriver::getFormat () const {
    switch (this->m_audioSpec.format) {
	case AUDIO_U8:
	case AUDIO_S8:
	    return AV_SAMPLE_FMT_U8;
	case AUDIO_U16MSB:
	case AUDIO_U16LSB:
	case AUDIO_S16LSB:
	case AUDIO_S16MSB:
	    return AV_SAMPLE_FMT_S16;
	case AUDIO_S32LSB:
	case AUDIO_S32MSB:
	    return AV_SAMPLE_FMT_S32;
	case AUDIO_F32LSB:
	case AUDIO_F32MSB:
	    return AV_SAMPLE_FMT_FLT;
	default:
	    sLog.exception ("Cannot convert from SDL format to ffmpeg format, aborting...");
    }
}

int SDLAudioDriver::getSampleRate () const { return this->m_audioSpec.freq; }

int SDLAudioDriver::getChannels () const { return this->m_audioSpec.channels; }

const SDL_AudioSpec& SDLAudioDriver::getSpec () const { return this->m_audioSpec; }

SDL_mutex* SDLAudioDriver::getStreamMutex () const { return this->m_streamListMutex; }