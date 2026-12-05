// mp3writer.h
//
// Copyright (C) 2026 Kristofer Berggren
// All rights reserved.
//
// namp is distributed under the GPLv2 license, see LICENSE for details.
//

#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

struct lame_global_struct;

// Encodes interleaved float samples to a VBR mp3 file using libmp3lame.
class Mp3Writer
{
public:
  Mp3Writer();
  ~Mp3Writer();

  // Takes ownership of p_File, which must be opened for reading and writing
  // and be empty. Supports one or two channels.
  bool Open(FILE* p_File, int p_SampleRate, int p_Channels, std::string& p_Error);
  bool Write(const float* p_Samples, size_t p_Frames);

  // Flushes the encoder and writes the VBR header, so that the file reports
  // the right length and seeks properly.
  bool Close();

  bool IsOpen() const { return (m_File != NULL); }
  uint64_t GetFrames() const { return m_Frames; }
  int GetSampleRate() const { return m_SampleRate; }

private:
  Mp3Writer(const Mp3Writer&);
  Mp3Writer& operator=(const Mp3Writer&);

private:
  lame_global_struct* m_Lame;
  FILE* m_File;
  int m_SampleRate;
  int m_Channels;
  uint64_t m_Frames;
  bool m_Failed;
  std::vector<unsigned char> m_Buf;
};
