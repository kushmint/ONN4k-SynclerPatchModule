// Frame rate of a stream from the timestamps of its first access units (decode order, so B-frames come
// out of order, and Matroska rounds to 1 ms). Pure code: tested on the host by tests/frame_rate_test.cpp.
#pragma once
#include <stdint.h>

#include <algorithm>

class FrameRateProbe
{
public:
  static const int kFrames = 48;

  void reset() { n_ = 0; tries_ = 0; done_ = false; }

  // Returns true once, when the rate is known (*fps set).
  bool add(int64_t ptsUs, float* fps)
  {
    if (done_)
      return false;
    pts_[n_++] = ptsUs;
    if (n_ < kFrames)
      return false;
    n_ = 0;
    std::sort(pts_, pts_ + kFrames);
    // Both ends can have gaps: frames already sent before the first one (measured: up to the 7th), and
    // frames still to come. Only the middle is complete.
    const int a = 12, b = 36;
    const int64_t span = pts_[b] - pts_[a];
    bool even = span > 0;
    for (int i = a; even && i < b; i++)
    {
      const int64_t d = (pts_[i + 1] - pts_[i]) * (b - a);
      even = d > span / 2 && d < span * 3 / 2;
    }
    if (!even)
    {
      done_ = ++tries_ >= 10; // variable rate or broken timestamps: leave the display alone
      return false;
    }
    done_ = true;
    *fps = (b - a) * 1e6f / span;
    return true;
  }

private:
  int64_t pts_[kFrames];
  int n_ = 0, tries_ = 0;
  bool done_ = false;
};

// 24 fps film. 23.976 and 24.000 can't be told apart over so few frames; nearly all of it is 23.976.
inline bool isFilmRate(float fps) { return fps > 23.6f && fps < 24.4f; }

// Index of the best display rate for film among n rates, or -1: 23.976 first, then 24.
inline int pickFilmMode(const float* rates, int n)
{
  int best = -1;
  for (int i = 0; i < n; i++)
  {
    if (rates[i] < 23.9f || rates[i] > 24.1f)
      continue;
    if (best < 0 || rates[i] < rates[best])
      best = i;
  }
  return best;
}
