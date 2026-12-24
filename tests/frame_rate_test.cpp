// Host test: g++ -std=c++17 -Ijni tests/frame_rate_test.cpp && ./a.out [file with one pts (s) per line, decode order]
#include <cmath>
#include <cstdio>
#include <vector>
#include "frame_rate.h"
static int bad = 0;
static void check(const char* n, bool ok) { printf("%s %s\n", ok ? "ok  " : "FAIL", n); bad += !ok; }
static float run(const std::vector<int64_t>& p, size_t from = 0)
{ FrameRateProbe f; float r = 0; for (size_t i = from; i < p.size(); i++) if (f.add(p[i], &r)) return r; return 0; }
static std::vector<int64_t> gen(double fps, bool reorder)
{ std::vector<int64_t> v;
  for (int g = 0; g < 80; g++) for (int k = 0; k < 8; k++)
  { int d = k; 
    if (reorder) { static const int s[8] = {8, 4, 2, 1, 3, 6, 5, 7}; d = s[k]; }
    v.push_back(llround((g * 8 + d) * 1000.0 / fps) * 1000 + 1000000000000LL); } return v; }
int main(int c, char** a)
{
  for (bool b : {false, true}) for (double f : {23.976, 24.0, 25.0, 29.97, 50.0, 59.94})
  { float r = run(gen(f, b)); char n[80]; snprintf(n, sizeof n, "%.3f fps %s -> %.3f", f, b ? "B-frames" : "in order", r);
    check(n, fabs(r - f) < 0.35 && isFilmRate(r) == (f < 24.5)); }
  std::vector<int64_t> v; for (int i = 0; i < 2000; i++) v.push_back(i * 1000LL * (i % 2 ? 40 : 37)); check("uneven timestamps ignored", run(v) == 0);
  const float tcl[] = {59.94006f, 60.000004f, 50.f, 29.97003f, 30.f, 25.f, 23.976025f, 24.000002f};
  check("TCL modes -> 23.976", pickFilmMode(tcl, 8) == 6); check("only 24.000", pickFilmMode(tcl + 7, 1) == 0); check("no film mode", pickFilmMode(tcl, 6) == -1);
  if (c > 1) { std::vector<int64_t> p; FILE* f = fopen(a[1], "r"); double t; while (f && fscanf(f, "%lf%*[^\n]", &t) == 1) p.push_back(llround(t * 1e6));
    int n = 0, ok = 0; for (size_t s = 0; s + 480 < p.size(); s += 1) { n++; ok += isFilmRate(run(p, s)); }
    char m[80]; snprintf(m, sizeof m, "real file: 24 fps found from %d of %d start points", ok, n); check(m, n > 0 && ok == n); }
  return bad;
}
