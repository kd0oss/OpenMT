/* OpenMT Radio: bass and treble control for the speaker.  Two shelving filters (RBJ audio EQ cookbook, shelf slope 1):
 * the bass shelf lifts or cuts everything below about 250 Hz, the treble shelf everything above about 2 kHz.  Both at
 * 0 dB is no filter at all: the samples pass unchanged.  No Qt, so the filter can be tested on its own. */

#ifndef OPENMT_TONE_CONTROL_H
#define OPENMT_TONE_CONTROL_H

#include <cstddef>
#include <cstdint>

namespace openmt
{

class ToneControl
{
public:
    static constexpr double BASS_HZ   = 250.0;
    static constexpr double TREBLE_HZ = 2000.0;
    static constexpr double MAX_DB    = 12.0;           /* the controls are limited to plus and minus this */

    ToneControl();

    /* The sample rate of the audio and the two gains in dB (a positive gain lifts).  The gains are limited to MAX_DB.
       The filter state is kept when only the gains change, so turning a control makes no click. */
    void configure(double sampleRate, double bassDb, double trebleDb);

    /* True when a filter is in use (a gain is not 0 dB) */
    bool active() const;

    /* In place.  Does nothing when the filter is not in use. */
    void process(float* samples, size_t count);

    /* The gain of the two filters together at a frequency (a factor, 1.0 is no change); for tests */
    double response(double freqHz) const;

    void reset();

private:
    struct Biquad
    {
        double b0, b1, b2, a1, a2;      /* divided by a0 */
        double x1, x2, y1, y2;          /* the last two inputs and outputs */
    };

    static void design(Biquad& f, bool treble, double sampleRate, double hz, double db);
    static double biquadResponse(const Biquad& f, double sampleRate, double freqHz);

    double rate_;
    double bassDb_;
    double trebleDb_;
    Biquad bass_;
    Biquad treble_;
};

}

#endif
