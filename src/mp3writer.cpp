// mp3writer.cpp
//
// Copyright (C) 2026 Kristofer Berggren
// All rights reserved.
//
// namp is distributed under the GPLv2 license, see LICENSE for details.
//

#include "mp3writer.h"

#include <algorithm>
#include <cstdarg>

#include <lame/lame.h>

// VBR quality 2 is about 190 kbit/s (lame -V2)
static const int s_VbrQuality = 2;
static const size_t s_ChunkFrames = 4096;

static void LameSilent(const char*, va_list)
{
}

Mp3Writer::Mp3Writer()
  : m_Lame(NULL)
  , m_File(NULL)
  , m_SampleRate(0)
  , m_Channels(0)
  , m_Frames(0)
  , m_Failed(false)
{
}

Mp3Writer::~Mp3Writer()
{
  Close();
}

bool Mp3Writer::Open(FILE* p_File, int p_SampleRate, int p_Channels, std::string& p_Error)
{
  Close();

  if (p_File == NULL)
  {
    p_Error = "no file to write to";
    return false;
  }

  if ((p_Channels < 1) || (p_Channels > 2))
  {
    p_Error = "unsupported channel count " + std::to_string(p_Channels);
    fclose(p_File);
    return false;
  }

  m_Lame = lame_init();
  if (m_Lame == NULL)
  {
    p_Error = "mp3 encoder init failed";
    fclose(p_File);
    return false;
  }

  lame_set_errorf(m_Lame, LameSilent);
  lame_set_debugf(m_Lame, LameSilent);
  lame_set_msgf(m_Lame, LameSilent);
  lame_set_in_samplerate(m_Lame, p_SampleRate);
  lame_set_num_channels(m_Lame, p_Channels);
  lame_set_mode(m_Lame, (p_Channels == 1) ? MONO : JOINT_STEREO);
  lame_set_VBR(m_Lame, vbr_default);
  lame_set_VBR_q(m_Lame, s_VbrQuality);
  lame_set_bWriteVbrTag(m_Lame, 1);
  if (lame_init_params(m_Lame) < 0)
  {
    p_Error = "mp3 encoder does not support " + std::to_string(p_SampleRate) + " Hz, " +
      std::to_string(p_Channels) + " channels";
    lame_close(m_Lame);
    m_Lame = NULL;
    fclose(p_File);
    return false;
  }

  m_File = p_File;
  m_SampleRate = p_SampleRate;
  m_Channels = p_Channels;
  m_Frames = 0;
  m_Failed = false;
  m_Buf.resize(s_ChunkFrames * 5 / 4 + 7200);
  return true;
}

bool Mp3Writer::Write(const float* p_Samples, size_t p_Frames)
{
  if ((m_File == NULL) || m_Failed) return false;

  while (p_Frames > 0)
  {
    const size_t frames = std::min(p_Frames, s_ChunkFrames);
    const int len = (m_Channels == 2)
      ? lame_encode_buffer_interleaved_ieee_float(m_Lame, p_Samples, static_cast<int>(frames),
                                                  m_Buf.data(), static_cast<int>(m_Buf.size()))
      : lame_encode_buffer_ieee_float(m_Lame, p_Samples, NULL, static_cast<int>(frames),
                                      m_Buf.data(), static_cast<int>(m_Buf.size()));
    if ((len < 0) || (fwrite(m_Buf.data(), 1, static_cast<size_t>(len), m_File) != static_cast<size_t>(len)))
    {
      m_Failed = true;
      return false;
    }

    m_Frames += frames;
    p_Samples += frames * static_cast<size_t>(m_Channels);
    p_Frames -= frames;
  }

  return true;
}

bool Mp3Writer::Close()
{
  if (m_File == NULL) return true;

  bool ok = !m_Failed;
  if (ok)
  {
    const int len = lame_encode_flush(m_Lame, m_Buf.data(), static_cast<int>(m_Buf.size()));
    ok = (len >= 0) && (fwrite(m_Buf.data(), 1, static_cast<size_t>(len), m_File) == static_cast<size_t>(len));
  }

  if (ok)
  {
    // rewrites the placeholder first frame as the Xing / LAME VBR header
    lame_mp3_tags_fid(m_Lame, m_File);
    ok = (ferror(m_File) == 0);
  }

  ok = (fclose(m_File) == 0) && ok;
  m_File = NULL;
  lame_close(m_Lame);
  m_Lame = NULL;
  return ok;
}
