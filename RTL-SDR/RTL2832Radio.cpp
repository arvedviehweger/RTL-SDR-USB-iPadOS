//
//  RTL2832Radio.cpp
//  RTL-SDR
//
//  Device control of the dext on top of RTL2832Device from gnuradio4-blocks
//  (MIT, third_party/gnuradio4-blocks, compiled unmodified). RTL2832Device
//  programs the RTL2832U and the R820T/R828D/R860 or E4000 tuner; this file
//  maps the user client commands onto it with librtlsdr's semantics, so that
//  the app and rtl_tcp clients see the same behaviour as before.
//
//  Where the code comes from:
//    * RTL2832Device (gnuradio4-blocks, MIT): demodulator and tuner init,
//      tuning, gain, sample rate, sample clock correction, buffer reset.
//    * WebRTLSDRPort.cpp (ported from webrtlsdr, Apache-2.0): bias tee,
//      direct sampling, tuner standby, R828D input switching and the RTL-SDR
//      Blog V4's upconverter. This file only calls those functions; it
//      contains no webrtlsdr code.
//    * Values kept compatible with librtlsdr, marked "librtlsdr-compatible"
//      below: the gain step lists, the accepted sample rate ranges, the test
//      mode register values and the return codes. These are numbers and
//      behaviour clients rely on; no librtlsdr code is used.
//    * Everything else - the command mapping, frequency correction of the
//      tuner, the state handling, the RTL-SDR Blog V4L (R828S) support - is
//      written for this project. The V4L support was written clean-room from
//      the vendor's datasheet and measurements on the device; see "RTL-SDR
//      Blog V4L" below.
//

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <new>
#include <os/log.h>

#include <gnuradio-4.0/sdr/RTL2832Device.hpp>

#include "RTL2832Radio.h"
#include "WebRTLSDRPort.h"
#include "usb_driverkit.h"

using gr::blocks::sdr::RTL2832Device;
using gr::blocks::sdr::TunerType;

/* librtlsdr-compatible: -EINVAL for an unsupported sample rate. */
#define RTL2832RADIO_EINVAL        (-22)

/* Sample rate at open, until a client sets one. */
#define RTL2832RADIO_DEFAULT_RATE  2048000u

/* librtlsdr-compatible: the gain steps in tenths of a dB that librtlsdr
 * reports for these tuners. rtl_tcp clients have the same lists built in;
 * the dongle-info header announces their count and
 * kRTLSDRMethodSetGainByIndex picks one of them. */
static const int kR82xxGains[] = {
    0, 9, 14, 27, 37, 77, 87, 125, 144, 157, 166, 197, 207, 229, 254,
    280, 297, 328, 338, 364, 372, 386, 402, 421, 434, 439, 445, 480, 496,
};
static const int kE4000Gains[] = {
    -10, 15, 40, 65, 90, 115, 140, 165, 190, 215, 240, 290, 340, 420,
};

struct RTL2832Radio {
    RTL2832Device dev;
    bool          blogV4          = false;  /* RTL-SDR Blog V4 (R828D)       */
    bool          blogV4L         = false;  /* RTL-SDR Blog V4L (R828S)      */
    int           v4lPath         = -1;     /* V4L input path, -1: not set   */
    uint64_t      centerFreq      = 0;      /* last tuned frequency, 0: none */
    uint32_t      sampleRate      = 0;
    int           ppm             = 0;
    bool          manualGain      = false;
    int           gainTenthDb     = 0;
    int           directSampling  = 0;      /* 0 off, 1 I-ADC, 2 Q-ADC       */
    int           r828dInput      = -1;     /* -1: not set yet               */
    bool          bandwidthWarned = false;
};

/* ===========================================================================
 * MARK: - Helpers
 * ======================================================================== */

static int RTL2832Radio_Fail(const char *what, const std::string &error)
{
    os_log(OS_LOG_DEFAULT, "[rtl2832] %{public}s: %{public}s", what, error.c_str());
    return -1;
}

static bool RTL2832Radio_IsR82xx(const RTL2832Radio *r)
{
    return r->dev._tunerType == TunerType::r820t || r->dev._tunerType == TunerType::r828d ||
           r->dev._tunerType == TunerType::r828s;
}

/* The tuner PLL and the demodulator's NCO run from one crystal, which is off
 * by r->ppm. RTL2832Device calculates with the nominal crystal, so it is
 * given the frequency that lands on `freq` with the actual one. */
static double RTL2832Radio_Corrected(const RTL2832Radio *r, uint64_t freq)
{
    return (double)freq * 1e6 / (1e6 + (double)r->ppm);
}

static int RTL2832Radio_ApplyGain(RTL2832Radio *r)
{
    if (r->manualGain) {
        if (auto res = r->dev.setTunerGain((float)r->gainTenthDb / 10.0f); !res)
            return RTL2832Radio_Fail("set tuner gain", res.error());
    } else {
        if (auto res = r->dev.setGainMode(true); !res)
            return RTL2832Radio_Fail("set auto gain", res.error());
    }
    return 0;
}

/* ===========================================================================
 * MARK: - RTL-SDR Blog V4L
 *
 * Written clean-room, without librtlsdr, the rtl-sdr-blog fork or any other
 * driver that supports this board. Sources:
 *   [DS] RTL-SDR Blog V4L Datasheet V1.0 (rtl-sdr.com): R828S tuner,
 *        500 kHz - 1.766 GHz, HF through an upconverter with a 28.8 MHz LO,
 *        diplexer front end.
 *   [M]  Measurements on a V4L (USB "RTLSDRBlog" / "Blog V4L") on 2026-11-29
 *        with an antenna attached:
 *        - the R828S answers on I2C like an R820T; with the R820T's VCO
 *          power reference 2 its PLL fails to lock on most frequencies,
 *          with reference 1 (TunerType::r828s) it locks on all tested;
 *        - the air input (R5[6:5] = 0, R6[3] = 0) carries VHF and UHF, the
 *          cable 1 and 2 inputs carry nothing there;
 *        - HF arrives on cable 1 (R5[6:5] = 3, R6[3] = 0) only while GPIO5
 *          is 0, tuned to f + 28.8 MHz: noise floor 5-9 dB up, AM carriers
 *          on the 5 kHz raster, the upconverter LO at "0 Hz";
 *        - above HF, GPIO5 = 1 makes no difference to signals and lowers
 *          the 57.6 MHz clock line by 4 dB, so the upconverter is off there.
 * The input encodings tried (air: R5[6:5] = 0, R6[3] = 0; cable 1:
 * R5[6:5] = 3, R6[3] = 0; cable 2: R5[6:5] = 1, R6[3] = 1) are the ones of
 * the ported WebRTLSDR_R828DSelectInput() (webrtlsdr, Apache-2.0); the
 * measurements decided which of them the V4L uses. The GPIO helpers come
 * from WebRTLSDRPort.cpp.
 * ======================================================================== */

/* [DS] upconverter LO; HF below it goes through the upconverter. */
#define RTL2832RADIO_V4L_UPCONVERTER_LO  28800000u

enum { kV4LPathHF = 0, kV4LPathAir = 1 };

/* USB strings of the board [M]. */
static bool RTL2832Radio_IsBlogV4L(const char *manufacturer, const char *product)
{
    return strcmp(manufacturer, "RTLSDRBlog") == 0 && strcmp(product, "Blog V4L") == 0;
}

static uint64_t RTL2832Radio_V4LUpconvert(const RTL2832Radio *r, uint64_t freq)
{
    return (r->blogV4L && freq < RTL2832RADIO_V4L_UPCONVERTER_LO) ? RTL2832RADIO_V4L_UPCONVERTER_LO : 0;
}

/* Selects the input path for `freq` [M]. RTL2832Device's tuning leaves
 * R5/R6 alone, so the path is only written when it changes; a tuner init
 * resets it (v4lPath = -1). */
static int RTL2832Radio_V4LSelectPath(RTL2832Radio *r, uint64_t freq)
{
    int path = freq < RTL2832RADIO_V4L_UPCONVERTER_LO ? kV4LPathHF : kV4LPathAir;
    if (path == r->v4lPath)
        return 0;
    {
        auto gate = r->dev.i2cGate();
        if (!gate)
            return RTL2832Radio_Fail("V4L input: open I2C", gate.error());
        /* R6[3] cable 2 off; R5[6:5] cable 1 on for HF, off for air */
        if (auto res = r->dev.writeTunerRegMask(0x06, 0x00, 0x08); !res)
            return RTL2832Radio_Fail("V4L input", res.error());
        if (auto res = r->dev.writeTunerRegMask(0x05, path == kV4LPathHF ? 0x60 : 0x00, 0x60); !res)
            return RTL2832Radio_Fail("V4L input", res.error());
    }
    /* GPIO5 is no output at open [M]; 0 switches the upconverter in */
    if (WebRTLSDR_SetGpioOutput(r->dev, 5) != 0 ||
        WebRTLSDR_SetGpioBit(r->dev, 5, path == kV4LPathHF ? 0 : 1) != 0)
        return -1;
    r->v4lPath = path;
    return 0;
}

/* ===========================================================================
 * MARK: - Life cycle
 * ======================================================================== */

int RTL2832Radio_Open(RTL2832Radio **radio)
{
    *radio = nullptr;

    RTL2832Radio *r = new (std::nothrow) RTL2832Radio();
    if (!r)
        return -1;

    if (auto res = r->dev.open(0); !res) {
        RTL2832Radio_Fail("open", res.error());
        delete r;
        return -1;
    }

    const char *manufacturer = "";
    const char *product = "";
    usb_driverkit_get_info(nullptr, nullptr, &manufacturer, &product);
    r->blogV4 = r->dev._tunerType == TunerType::r828d &&
                WebRTLSDR_IsRtlSdrBlogV4(manufacturer, product);
    if (r->blogV4)
        os_log(OS_LOG_DEFAULT, "[rtl2832] RTL-SDR Blog V4: HF upconverter enabled below 28.8 MHz");

    /* The V4L's R828S was detected as an R820T. Its PLL needs the R828S
     * reference, also for the filter calibration of the tuner init. */
    r->blogV4L = r->dev._tunerType == TunerType::r820t &&
                 RTL2832Radio_IsBlogV4L(manufacturer, product);
    if (r->blogV4L) {
        r->dev._tunerType = TunerType::r828s;
        if (auto res = r->dev.initTuner(); !res) {
            RTL2832Radio_Fail("R828S tuner init", res.error());
            delete r;
            return -1;
        }
        os_log(OS_LOG_DEFAULT, "[rtl2832] RTL-SDR Blog V4L: R828S, HF upconverter enabled below 28.8 MHz");
    }

    if (RTL2832Radio_ApplyGain(r) != 0 ||
        RTL2832Radio_SetSampleRate(r, RTL2832RADIO_DEFAULT_RATE) != 0) {
        delete r;
        return -1;
    }
    *radio = r;
    return 0;
}

void RTL2832Radio_Close(RTL2832Radio *radio)
{
    delete radio;
}

/* ===========================================================================
 * MARK: - Commands
 * ======================================================================== */

int RTL2832Radio_SetCenterFreq(RTL2832Radio *r, uint64_t freq)
{
    if (r->directSampling) {
        if (WebRTLSDR_SetIfFrequency(r->dev, RTL2832Radio_Corrected(r, freq)) != 0)
            return -1;
    } else {
        uint64_t tunerFreq = freq + WebRTLSDR_R828DUpconvert(r->blogV4, freq) +
                             RTL2832Radio_V4LUpconvert(r, freq);
        double programmed = RTL2832Radio_Corrected(r, tunerFreq);

        if (auto res = r->dev.setCenterFrequency(programmed); !res)
            return RTL2832Radio_Fail("set center frequency", res.error());
        if (r->dev._tunerType == TunerType::r828d) {
            /* the Blog V4's own band filters, for the tuner's LO */
            if (r->blogV4 &&
                WebRTLSDR_R8xxSetMux(r->dev, programmed + gr::blocks::sdr::kIfFreq,
                                     kWebRTLSDRMuxCfgsRtlSdrBlogV4,
                                     kWebRTLSDRMuxCfgsRtlSdrBlogV4Count) != 0)
                return -1;
            if (WebRTLSDR_R828DSelectInput(r->dev, r->blogV4, freq, &r->r828dInput) != 0)
                return -1;
        }
        if (r->blogV4L && RTL2832Radio_V4LSelectPath(r, freq) != 0)
            return -1;
    }
    r->centerFreq = freq;
    return 0;
}

int RTL2832Radio_SetSampleRate(RTL2832Radio *r, uint32_t rate)
{
    /* librtlsdr-compatible: the ranges librtlsdr accepts. */
    if (!((rate > 225000 && rate <= 300000) || (rate > 900000 && rate <= 3200000)))
        return RTL2832RADIO_EINVAL;

    auto res = r->dev.setSampleRate((float)rate);
    if (!res)
        return RTL2832Radio_Fail("set sample rate", res.error());
    r->sampleRate = (uint32_t)*res;
    return 0;
}

int RTL2832Radio_SetTunerGainMode(RTL2832Radio *r, int manual)
{
    r->manualGain = (manual != 0);
    if (r->directSampling)
        return 0;                       /* applied when the tuner is back */
    return RTL2832Radio_ApplyGain(r);
}

/* librtlsdr-compatible: setting a gain also selects manual gain. */
int RTL2832Radio_SetTunerGain(RTL2832Radio *r, int gainTenthDb)
{
    r->gainTenthDb = gainTenthDb;
    r->manualGain = true;
    if (r->directSampling)
        return 0;
    return RTL2832Radio_ApplyGain(r);
}

int RTL2832Radio_SetGainByIndex(RTL2832Radio *r, uint32_t index)
{
    const int *gains = nullptr;
    uint32_t count = 0;
    if (RTL2832Radio_IsR82xx(r)) {
        gains = kR82xxGains;
        count = sizeof(kR82xxGains) / sizeof(kR82xxGains[0]);
    } else if (r->dev._tunerType == TunerType::e4000) {
        gains = kE4000Gains;
        count = sizeof(kE4000Gains) / sizeof(kE4000Gains[0]);
    }
    if (index >= count)
        return -1;
    return RTL2832Radio_SetTunerGain(r, gains[index]);
}

int RTL2832Radio_SetAgcMode(RTL2832Radio *r, int on)
{
    if (auto res = r->dev.setAgcMode(on != 0); !res)
        return RTL2832Radio_Fail("set AGC mode", res.error());
    return 0;
}

int RTL2832Radio_SetFreqCorrection(RTL2832Radio *r, int ppm)
{
    if (ppm == r->ppm)
        return -2;                      /* librtlsdr-compatible: unchanged */

    /* Sample clock: RTL2832Device programs the demodulator's correction. */
    if (auto res = r->dev.setFreqCorrection(ppm); !res)
        return RTL2832Radio_Fail("set frequency correction", res.error());
    r->ppm = ppm;

    /* Tuner: retune with the corrected frequency. */
    if (r->centerFreq)
        return RTL2832Radio_SetCenterFreq(r, r->centerFreq);
    return 0;
}

/* RTL2832Device keeps the tuner's IF filter at the width it sets up at open.
 * Accepted like librtlsdr does, so clients that send it keep working. */
int RTL2832Radio_SetTunerBandwidth(RTL2832Radio *r, uint32_t bandwidth)
{
    if (bandwidth != 0 && !r->bandwidthWarned) {
        r->bandwidthWarned = true;
        os_log(OS_LOG_DEFAULT, "[rtl2832] tuner bandwidth %u Hz requested, the IF filter stays at its default",
               bandwidth);
    }
    return 0;
}

/* Demodulator test mode: an 8-bit counter instead of samples.
 * librtlsdr-compatible: the register values librtlsdr writes. */
int RTL2832Radio_SetTestmode(RTL2832Radio *r, int on)
{
    if (auto res = r->dev.setDemodReg(0, 0x19, on ? 0x03 : 0x05, 1); !res)
        return RTL2832Radio_Fail("set test mode", res.error());
    return 0;
}

int RTL2832Radio_SetDirectSampling(RTL2832Radio *r, int mode)
{
    if (mode < 0 || mode > 2)
        return -1;
    if (mode == r->directSampling)
        return 0;

    if (mode) {
        /* the tuner goes into standby when direct sampling starts */
        bool closeTuner = (r->directSampling == 0) && RTL2832Radio_IsR82xx(r);
        if (WebRTLSDR_EnterDirectSampling(r->dev, mode, closeTuner) != 0)
            return -1;
        r->directSampling = mode;
    } else {
        if (WebRTLSDR_LeaveDirectSampling(r->dev) != 0)
            return -1;
        r->directSampling = 0;
        r->r828dInput = -1;             /* the tuner init reset the input */
        r->v4lPath = -1;
        if (RTL2832Radio_ApplyGain(r) != 0)
            return -1;
    }
    if (r->centerFreq)
        return RTL2832Radio_SetCenterFreq(r, r->centerFreq);
    return 0;
}

int RTL2832Radio_SetBiasTee(RTL2832Radio *r, int on)
{
    return WebRTLSDR_EnableBiasTee(r->dev, on != 0);
}

/* librtlsdr-compatible: librtlsdr does not support offset tuning on
 * R820T/R828D either and returns -2. */
int RTL2832Radio_SetOffsetTuning(RTL2832Radio *r, int on)
{
    (void)r;
    (void)on;
    return -2;
}

int RTL2832Radio_ResetBuffer(RTL2832Radio *r)
{
    if (auto res = r->dev.resetBuffer(); !res)
        return RTL2832Radio_Fail("reset buffer", res.error());
    return 0;
}

uint32_t RTL2832Radio_GetTunerType(const RTL2832Radio *r)
{
    switch (r->dev._tunerType) {
    case TunerType::e4000: return kRTL2832TunerE4000;
    case TunerType::r820t: return kRTL2832TunerR820T;
    case TunerType::r828d: return kRTL2832TunerR828D;
    /* no rtlsdr_tuner value of its own; same gain steps as the R820T */
    case TunerType::r828s: return kRTL2832TunerR820T;
    default:               return kRTL2832TunerUnknown;
    }
}

uint32_t RTL2832Radio_GetSampleRate(const RTL2832Radio *r)
{
    return r->sampleRate;
}
