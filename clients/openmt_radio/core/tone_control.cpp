#include "tone_control.h"

#include <cmath>

namespace openmt
{

static const double PI = 3.14159265358979323846;

static double limitDb(double db)
{
    if (!(db > -ToneControl::MAX_DB))               /* also a NaN */
        return -ToneControl::MAX_DB;
    if (db > ToneControl::MAX_DB)
        return ToneControl::MAX_DB;
    return db;
}

ToneControl::ToneControl() :
    rate_(48000.0),
    bassDb_(0.0),
    trebleDb_(0.0)
{
    design(bass_, false, rate_, BASS_HZ, 0.0);
    design(treble_, true, rate_, TREBLE_HZ, 0.0);
    reset();
}

void ToneControl::reset()
{
    bass_.x1 = bass_.x2 = bass_.y1 = bass_.y2 = 0.0;
    treble_.x1 = treble_.x2 = treble_.y1 = treble_.y2 = 0.0;
}

/* One shelf, from the audio EQ cookbook with the slope S = 1: alpha = sin(w0) / 2 * sqrt(2) */
void ToneControl::design(Biquad& f, bool treble, double sampleRate, double hz, double db)
{
    double A     = std::pow(10.0, db / 40.0);
    double w0    = 2.0 * PI * hz / sampleRate;
    double cosw  = std::cos(w0);
    double alpha = std::sin(w0) / 2.0 * std::sqrt(2.0);
    double t     = 2.0 * std::sqrt(A) * alpha;
    double b0, b1, b2, a0, a1, a2;

    if (!treble)
    {
        b0 = A * ((A + 1.0) - (A - 1.0) * cosw + t);
        b1 = 2.0 * A * ((A - 1.0) - (A + 1.0) * cosw);
        b2 = A * ((A + 1.0) - (A - 1.0) * cosw - t);
        a0 = (A + 1.0) + (A - 1.0) * cosw + t;
        a1 = -2.0 * ((A - 1.0) + (A + 1.0) * cosw);
        a2 = (A + 1.0) + (A - 1.0) * cosw - t;
    }
    else
    {
        b0 = A * ((A + 1.0) + (A - 1.0) * cosw + t);
        b1 = -2.0 * A * ((A - 1.0) + (A + 1.0) * cosw);
        b2 = A * ((A + 1.0) + (A - 1.0) * cosw - t);
        a0 = (A + 1.0) - (A - 1.0) * cosw + t;
        a1 = 2.0 * ((A - 1.0) - (A + 1.0) * cosw);
        a2 = (A + 1.0) - (A - 1.0) * cosw - t;
    }
    f.b0 = b0 / a0;
    f.b1 = b1 / a0;
    f.b2 = b2 / a0;
    f.a1 = a1 / a0;
    f.a2 = a2 / a0;
}

void ToneControl::configure(double sampleRate, double bassDb, double trebleDb)
{
    bool wasActive = active();

    if (!(sampleRate >= 2000.0))                    /* nothing sensible below this, also a NaN */
        sampleRate = 8000.0;
    rate_     = sampleRate;
    bassDb_   = limitDb(bassDb);
    trebleDb_ = limitDb(trebleDb);
    design(bass_, false, rate_, BASS_HZ, bassDb_);
    design(treble_, true, rate_, TREBLE_HZ, trebleDb_);
    if (!wasActive)
        reset();                                    /* the old state is from audio long ago */
}

bool ToneControl::active() const
{
    return std::fabs(bassDb_) >= 0.05 || std::fabs(trebleDb_) >= 0.05;
}

void ToneControl::process(float* samples, size_t count)
{
    if (!active())
        return;

    for (size_t i = 0U; i < count; i++)
    {
        double x = samples[i];
        double y = bass_.b0 * x + bass_.b1 * bass_.x1 + bass_.b2 * bass_.x2 - bass_.a1 * bass_.y1 - bass_.a2 * bass_.y2;

        bass_.x2 = bass_.x1;
        bass_.x1 = x;
        bass_.y2 = bass_.y1;
        bass_.y1 = y;

        double z = treble_.b0 * y + treble_.b1 * treble_.x1 + treble_.b2 * treble_.x2 - treble_.a1 * treble_.y1 - treble_.a2 * treble_.y2;

        treble_.x2 = treble_.x1;
        treble_.x1 = y;
        treble_.y2 = treble_.y1;
        treble_.y1 = z;
        samples[i] = (float)z;
    }
}

double ToneControl::biquadResponse(const Biquad& f, double sampleRate, double freqHz)
{
    double w   = 2.0 * PI * freqHz / sampleRate;
    double c1  = std::cos(w);
    double s1  = std::sin(w);
    double c2  = std::cos(2.0 * w);
    double s2  = std::sin(2.0 * w);
    double nre = f.b0 + f.b1 * c1 + f.b2 * c2;
    double nim = -(f.b1 * s1 + f.b2 * s2);
    double dre = 1.0 + f.a1 * c1 + f.a2 * c2;
    double dim = -(f.a1 * s1 + f.a2 * s2);

    return std::sqrt((nre * nre + nim * nim) / (dre * dre + dim * dim));
}

double ToneControl::response(double freqHz) const
{
    if (!active())
        return 1.0;
    return biquadResponse(bass_, rate_, freqHz) * biquadResponse(treble_, rate_, freqHz);
}

}
