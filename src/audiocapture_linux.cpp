// audiocapture_linux.cpp
//
// Copyright (C) 2026 Kristofer Berggren
// All rights reserved.
//
// namp is distributed under the GPLv2 license, see LICENSE for details.
//

// Captures audio output by recording the monitor source of the default
// output device (sink) of PulseAudio, or of PipeWire through its PulseAudio
// interface. No microphone is involved.

#include "audiocapture.h"

#include "log.h"

#include <atomic>
#include <memory>

#include <pulse/pulseaudio.h>

// Seconds of sound the ring buffer holds while the writer thread is delayed
static const int s_RingSeconds = 8;

// Highest sample rate of mp3, the server converts if the device uses more
static const int s_MaxSampleRate = 48000;

static const int s_Channels = 2;

class AudioCapturePulse : public AudioCapture
{
public:
  AudioCapturePulse()
    : m_Loop(NULL)
    , m_Context(NULL)
    , m_Stream(NULL)
    , m_SampleRate(0)
    , m_Dropped(0)
    , m_NeedsRestart(false)
  {
  }

  virtual ~AudioCapturePulse()
  {
    Stop();
  }

  virtual bool Start(const std::string& p_App, std::string& p_Error)
  {
    Stop();

    if (!p_App.empty())
    {
      p_Error = "recording a single application is only supported on macOS";
      return false;
    }

    m_NeedsRestart = false;
    m_SinkName.clear();
    m_MonitorName.clear();
    m_Loop = pa_threaded_mainloop_new();
    if (m_Loop == NULL)
    {
      p_Error = "pulseaudio init failed";
      return false;
    }

    m_Context = pa_context_new(pa_threaded_mainloop_get_api(m_Loop), "namp");
    pa_context_set_state_callback(m_Context, ContextStateCallback, this);
    pa_threaded_mainloop_lock(m_Loop);
    bool ok = (pa_threaded_mainloop_start(m_Loop) == 0) && Connect(p_Error);
    pa_threaded_mainloop_unlock(m_Loop);
    if (!ok)
    {
      if (p_Error.empty())
      {
        p_Error = "pulseaudio init failed";
      }

      Stop();
    }

    return ok;
  }

  virtual void Stop()
  {
    if (m_Loop == NULL) return;

    pa_threaded_mainloop_lock(m_Loop);
    if (m_Stream != NULL)
    {
      pa_stream_set_state_callback(m_Stream, NULL, NULL);
      pa_stream_set_read_callback(m_Stream, NULL, NULL);
      pa_stream_disconnect(m_Stream);
      pa_stream_unref(m_Stream);
      m_Stream = NULL;
    }

    if (m_Context != NULL)
    {
      pa_context_set_state_callback(m_Context, NULL, NULL);
      pa_context_set_subscribe_callback(m_Context, NULL, NULL);
      pa_context_disconnect(m_Context);
      pa_context_unref(m_Context);
      m_Context = NULL;
    }

    pa_threaded_mainloop_unlock(m_Loop);
    pa_threaded_mainloop_stop(m_Loop);
    pa_threaded_mainloop_free(m_Loop);
    m_Loop = NULL;
    Log::Info("capture stopped");
  }

  virtual int GetSampleRate() const
  {
    return m_SampleRate;
  }

  virtual int GetChannels() const
  {
    return s_Channels;
  }

  virtual size_t Read(float* p_Samples, size_t p_MaxCount)
  {
    return m_Ring ? m_Ring->Read(p_Samples, p_MaxCount) : 0;
  }

  virtual size_t GetDropped() const
  {
    return m_Dropped + (m_Ring ? m_Ring->GetDropped() : 0);
  }

  virtual bool NeedsRestart() const
  {
    return m_NeedsRestart;
  }

  virtual std::string GetSilenceHint() const
  {
    return "";
  }

private:
  // caller holds the mainloop lock
  bool Connect(std::string& p_Error)
  {
    if (pa_context_connect(m_Context, NULL, PA_CONTEXT_NOAUTOSPAWN, NULL) < 0)
    {
      p_Error = std::string("cannot connect to pulseaudio: ") + pa_strerror(pa_context_errno(m_Context));
      return false;
    }

    while (pa_context_get_state(m_Context) != PA_CONTEXT_READY)
    {
      if (!PA_CONTEXT_IS_GOOD(pa_context_get_state(m_Context)))
      {
        p_Error = std::string("cannot connect to pulseaudio: ") + pa_strerror(pa_context_errno(m_Context));
        return false;
      }

      pa_threaded_mainloop_wait(m_Loop);
    }

    // find the default output device, then its monitor source and rate
    if (!WaitFor(pa_context_get_server_info(m_Context, ServerInfoCallback, this)) || m_SinkName.empty())
    {
      p_Error = "no default audio output device";
      return false;
    }

    if (!WaitFor(pa_context_get_sink_info_by_name(m_Context, m_SinkName.c_str(), SinkInfoCallback, this)) ||
        m_MonitorName.empty())
    {
      p_Error = "no monitor source for audio output device " + m_SinkName;
      return false;
    }

    pa_sample_spec spec;
    spec.format = PA_SAMPLE_FLOAT32NE;
    spec.rate = static_cast<uint32_t>(m_SampleRate);
    spec.channels = static_cast<uint8_t>(s_Channels);
    if (m_Ring)
    {
      m_Dropped += m_Ring->GetDropped();
    }

    m_Ring.reset(new SampleRing(static_cast<size_t>(m_SampleRate) * s_Channels * s_RingSeconds));

    m_Stream = pa_stream_new(m_Context, "record", &spec, NULL);
    if (m_Stream == NULL)
    {
      p_Error = std::string("cannot create record stream: ") + pa_strerror(pa_context_errno(m_Context));
      return false;
    }

    pa_stream_set_state_callback(m_Stream, StreamStateCallback, this);
    pa_stream_set_read_callback(m_Stream, StreamReadCallback, this);

    // deliver in small pieces, for a level meter that keeps up
    pa_buffer_attr attr;
    attr.maxlength = static_cast<uint32_t>(-1);
    attr.tlength = static_cast<uint32_t>(-1);
    attr.prebuf = static_cast<uint32_t>(-1);
    attr.minreq = static_cast<uint32_t>(-1);
    attr.fragsize = static_cast<uint32_t>(pa_usec_to_bytes(20000, &spec));
    if (pa_stream_connect_record(m_Stream, m_MonitorName.c_str(), &attr, PA_STREAM_ADJUST_LATENCY) < 0)
    {
      p_Error = std::string("cannot record from ") + m_MonitorName + ": " +
        pa_strerror(pa_context_errno(m_Context));
      return false;
    }

    while (pa_stream_get_state(m_Stream) != PA_STREAM_READY)
    {
      if (!PA_STREAM_IS_GOOD(pa_stream_get_state(m_Stream)))
      {
        p_Error = std::string("cannot record from ") + m_MonitorName + ": " +
          pa_strerror(pa_context_errno(m_Context));
        return false;
      }

      pa_threaded_mainloop_wait(m_Loop);
    }

    // get told when another output device becomes the default
    pa_context_set_subscribe_callback(m_Context, SubscribeCallback, this);
    pa_operation* operation = pa_context_subscribe(m_Context, PA_SUBSCRIPTION_MASK_SERVER, NULL, NULL);
    if (operation != NULL)
    {
      pa_operation_unref(operation);
    }

    Log::Info("capture started, source %s, %d Hz, %d channels", m_MonitorName.c_str(), m_SampleRate, s_Channels);
    return true;
  }

  // caller holds the mainloop lock
  bool WaitFor(pa_operation* p_Operation)
  {
    if (p_Operation == NULL) return false;

    while (pa_operation_get_state(p_Operation) == PA_OPERATION_RUNNING)
    {
      if (!PA_CONTEXT_IS_GOOD(pa_context_get_state(m_Context))) break;

      pa_threaded_mainloop_wait(m_Loop);
    }

    const bool ok = (pa_operation_get_state(p_Operation) == PA_OPERATION_DONE);
    pa_operation_unref(p_Operation);
    return ok;
  }

  static void ContextStateCallback(pa_context* p_Context, void* p_UserData)
  {
    AudioCapturePulse* self = static_cast<AudioCapturePulse*>(p_UserData);
    if (!PA_CONTEXT_IS_GOOD(pa_context_get_state(p_Context)) && (self->m_Stream != NULL))
    {
      // lost the server while recording
      Log::Warning("connection to sound server lost, restart needed");
      self->m_NeedsRestart = true;
    }

    pa_threaded_mainloop_signal(self->m_Loop, 0);
  }

  static void ServerInfoCallback(pa_context*, const pa_server_info* p_Info, void* p_UserData)
  {
    AudioCapturePulse* self = static_cast<AudioCapturePulse*>(p_UserData);
    if ((p_Info != NULL) && (p_Info->default_sink_name != NULL))
    {
      self->m_SinkName = p_Info->default_sink_name;
    }

    pa_threaded_mainloop_signal(self->m_Loop, 0);
  }

  static void SinkInfoCallback(pa_context*, const pa_sink_info* p_Info, int p_IsLast, void* p_UserData)
  {
    AudioCapturePulse* self = static_cast<AudioCapturePulse*>(p_UserData);
    if ((p_IsLast == 0) && (p_Info != NULL))
    {
      if (p_Info->monitor_source_name != NULL)
      {
        self->m_MonitorName = p_Info->monitor_source_name;
      }

      self->m_SampleRate = std::min(static_cast<int>(p_Info->sample_spec.rate), s_MaxSampleRate);
    }

    pa_threaded_mainloop_signal(self->m_Loop, 0);
  }

  static void StreamStateCallback(pa_stream* p_Stream, void* p_UserData)
  {
    AudioCapturePulse* self = static_cast<AudioCapturePulse*>(p_UserData);
    if (pa_stream_get_state(p_Stream) == PA_STREAM_FAILED)
    {
      Log::Warning("record stream failed, restart needed");
      self->m_NeedsRestart = true;
    }

    pa_threaded_mainloop_signal(self->m_Loop, 0);
  }

  static void StreamReadCallback(pa_stream* p_Stream, size_t, void* p_UserData)
  {
    AudioCapturePulse* self = static_cast<AudioCapturePulse*>(p_UserData);
    while (pa_stream_readable_size(p_Stream) > 0)
    {
      const void* data = NULL;
      size_t len = 0;
      if ((pa_stream_peek(p_Stream, &data, &len) < 0) || (len == 0)) break;

      // data is NULL for a hole in the stream, which is left out
      if (data != NULL)
      {
        self->m_Ring->Write(static_cast<const float*>(data), len / sizeof(float));
      }

      pa_stream_drop(p_Stream);
    }
  }

  static void SubscribeCallback(pa_context* p_Context, pa_subscription_event_type_t, uint32_t, void* p_UserData)
  {
    pa_operation* operation = pa_context_get_server_info(p_Context, ServerChangeCallback, p_UserData);
    if (operation != NULL)
    {
      pa_operation_unref(operation);
    }
  }

  static void ServerChangeCallback(pa_context*, const pa_server_info* p_Info, void* p_UserData)
  {
    AudioCapturePulse* self = static_cast<AudioCapturePulse*>(p_UserData);
    if ((p_Info != NULL) && (p_Info->default_sink_name != NULL) && (self->m_SinkName != p_Info->default_sink_name))
    {
      // carry on with the monitor source of the new default output device
      Log::Info("default output device changed, now %s, was %s, restart needed", p_Info->default_sink_name,
                self->m_SinkName.c_str());
      self->m_NeedsRestart = true;
    }
  }

private:
  pa_threaded_mainloop* m_Loop;
  pa_context* m_Context;
  pa_stream* m_Stream;
  std::string m_SinkName;
  std::string m_MonitorName;
  int m_SampleRate;
  std::unique_ptr<SampleRing> m_Ring;
  size_t m_Dropped;
  std::atomic<bool> m_NeedsRestart;
};

AudioCapture* AudioCapture::Create()
{
  return new AudioCapturePulse();
}
