/*
 * Copyright © 2019-2023 Synthstrom Audible Limited
 *
 * This file is part of The Synthstrom Audible Deluge Firmware.
 *
 * The Synthstrom Audible Deluge Firmware is free software: you can redistribute it and/or modify it under the
 * terms of the GNU General Public License as published by the Free Software Foundation,
 * either version 3 of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY;
 * without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along with this program.
 * If not, see <https://www.gnu.org/licenses/>.
 */

#include "gui/ui/param_freq_display.h"

#include "definitions_cxx.hpp"
#include "dsp/fast_math.h"
#include "gui/views/view.h"
#include "hid/display/oled.h"
#include "model/clip/instrument_clip.h"
#include "model/drum/drum.h"
#include "model/instrument/kit.h"
#include "model/mod_controllable/mod_controllable_audio.h"
#include "model/settings/runtime_feature_settings.h"
#include "model/song/song.h"
#include "modulation/envelope.h"
#include "modulation/sidechain/sidechain.h"
#include "processing/sound/sound.h"
#include "util/functions.h"
#include "util/lookuptables/lookuptables.h"

#include <algorithm>
#include <cmath>

namespace params = deluge::modulation::params;

namespace deluge::gui::param_freq_display {

namespace {

// The filter DSP maps a full-scale (q31) frequency value linearly onto the angle range of its tan
// lookup, whose top entry is arctan-ed back to pi*f/fs (dsp/filter/filter.h curveFrequency +
// lookuptables tanTable): full scale = 20.2 kHz at 44.1 kHz.
constexpr float kMaxFilterHz = 20211.4f;
constexpr float kQ31 = 2147483648.0f;
// LFO/mod-FX rate final values are per-sample increments of a uint32 phase (modulation/lfo.h,
// ModFXProcessor), so Hz = value * fs / 2^32.
constexpr float kPhasePerSample = (float)kSampleRate / 4294967296.0f;
// Envelope stages complete when pos (advanced by finalValue per sample) reaches 2^23
// (modulation/envelope.cpp).
constexpr float kEnvelopeStageLength = 8388608.0f;
// Unsynced arp: gatePos += (rate >> 5) >> 8 per sample, one note per 2^24 (arpeggiator.cpp), so
// notes/sec = rate * fs / 2^37.
constexpr float kArpNotesPerSample = (float)kSampleRate / 137438953472.0f;

enum class FreqParam {
	NONE,
	LPF_PATCHED,
	HPF_PATCHED,
	LPF_GLOBAL,
	HPF_GLOBAL,
	BASS,
	TREBLE,
	EQ_GAIN,
	LFO_RATE,
	MOD_FX_RATE,
	ARP_RATE,
	ENV_ATTACK,
	ENV_DECAY,
	ENV_RELEASE,
	DELAY_RATE_PATCHED,
	DELAY_RATE_GLOBAL,
	MB_LOW_CROSSOVER,
	MB_HIGH_CROSSOVER,
	MB_ATTACK,
	MB_RELEASE,
	MB_BAND_LEVEL,
	MB_OUTPUT_GAIN,
	DELAY_LPF,
	DELAY_HPF,
};

enum class Unit { HZ, SECONDS, DECIBELS };

FreqParam identify(params::Kind kind, int32_t paramID) {
	if (kind == params::Kind::PATCHED) {
		switch (paramID) {
		case params::LOCAL_LPF_FREQ:
			return FreqParam::LPF_PATCHED;
		case params::LOCAL_HPF_FREQ:
			return FreqParam::HPF_PATCHED;
		case params::GLOBAL_LFO_FREQ_1:
		case params::GLOBAL_LFO_FREQ_2:
		case params::LOCAL_LFO_LOCAL_FREQ_1:
		case params::LOCAL_LFO_LOCAL_FREQ_2:
			return FreqParam::LFO_RATE;
		case params::GLOBAL_MOD_FX_RATE:
			return FreqParam::MOD_FX_RATE;
		case params::GLOBAL_ARP_RATE:
			return FreqParam::ARP_RATE;
		case params::GLOBAL_DELAY_RATE:
			return FreqParam::DELAY_RATE_PATCHED;
		default:
			if (paramID >= params::LOCAL_ENV_0_ATTACK && paramID <= params::LOCAL_ENV_3_ATTACK) {
				return FreqParam::ENV_ATTACK;
			}
			if (paramID >= params::LOCAL_ENV_0_DECAY && paramID <= params::LOCAL_ENV_3_DECAY) {
				return FreqParam::ENV_DECAY;
			}
			if (paramID >= params::LOCAL_ENV_0_RELEASE && paramID <= params::LOCAL_ENV_3_RELEASE) {
				return FreqParam::ENV_RELEASE;
			}
			break;
		}
	}
	else if (kind == params::Kind::UNPATCHED_SOUND || kind == params::Kind::UNPATCHED_GLOBAL) {
		if (paramID == params::UNPATCHED_BASS_FREQ) {
			return FreqParam::BASS;
		}
		if (paramID == params::UNPATCHED_TREBLE_FREQ) {
			return FreqParam::TREBLE;
		}
		if (paramID == params::UNPATCHED_BASS || paramID == params::UNPATCHED_TREBLE) {
			return FreqParam::EQ_GAIN;
		}
		if (paramID == params::UNPATCHED_MB_COMPRESSOR_LOW_CROSSOVER) {
			return FreqParam::MB_LOW_CROSSOVER;
		}
		if (paramID == params::UNPATCHED_DELAY_LPF) {
			return FreqParam::DELAY_LPF;
		}
		if (paramID == params::UNPATCHED_DELAY_HPF) {
			return FreqParam::DELAY_HPF;
		}
		if (paramID == params::UNPATCHED_MB_COMPRESSOR_HIGH_CROSSOVER) {
			return FreqParam::MB_HIGH_CROSSOVER;
		}
		if (paramID == params::UNPATCHED_MB_COMPRESSOR_ATTACK) {
			return FreqParam::MB_ATTACK;
		}
		if (paramID == params::UNPATCHED_MB_COMPRESSOR_RELEASE) {
			return FreqParam::MB_RELEASE;
		}
		if (paramID == params::UNPATCHED_MB_COMPRESSOR_LOW_LEVEL || paramID == params::UNPATCHED_MB_COMPRESSOR_MID_LEVEL
		    || paramID == params::UNPATCHED_MB_COMPRESSOR_HIGH_LEVEL) {
			return FreqParam::MB_BAND_LEVEL;
		}
		if (paramID == params::UNPATCHED_MB_COMPRESSOR_OUTPUT_GAIN) {
			return FreqParam::MB_OUTPUT_GAIN;
		}
		// Ids below exist only in the GlobalEffectable section and would collide with sound-only
		// unpatched ids, so require the GLOBAL kind for them
		if (kind == params::Kind::UNPATCHED_GLOBAL) {
			switch (paramID) {
			case params::UNPATCHED_LPF_FREQ:
				return FreqParam::LPF_GLOBAL;
			case params::UNPATCHED_HPF_FREQ:
				return FreqParam::HPF_GLOBAL;
			case params::UNPATCHED_MOD_FX_RATE:
				return FreqParam::MOD_FX_RATE;
			case params::UNPATCHED_ARP_RATE:
				return FreqParam::ARP_RATE;
			case params::UNPATCHED_DELAY_RATE:
				return FreqParam::DELAY_RATE_GLOBAL;
			default:
				break;
			}
		}
	}
	return FreqParam::NONE;
}

// LFO and arp rates are only meaningful in Hz while free-running; when tempo-synced the display
// would be wrong, so the reading is suppressed.
bool isFreeRunning(FreqParam which, params::Kind kind, int32_t paramID) {
	if (which == FreqParam::LFO_RATE) {
		// Patched LFO params only exist on Sounds, so the active ModControllable is a Sound
		auto* sound = static_cast<Sound*>(view.activeModControllableModelStack.modControllable);
		if (sound == nullptr) {
			return false;
		}
		LFO_ID lfoId;
		switch (paramID) {
		case params::GLOBAL_LFO_FREQ_1:
			lfoId = LFO1_ID;
			break;
		case params::LOCAL_LFO_LOCAL_FREQ_1:
			lfoId = LFO2_ID;
			break;
		case params::GLOBAL_LFO_FREQ_2:
			lfoId = LFO3_ID;
			break;
		default:
			lfoId = LFO4_ID;
			break;
		}
		return sound->lfoConfig[lfoId].syncLevel == SYNC_LEVEL_NONE;
	}
	if (which == FreqParam::DELAY_RATE_PATCHED || which == FreqParam::DELAY_RATE_GLOBAL) {
		// Delay time only reads truthfully while the delay is unsynced (it defaults to synced)
		auto* modControllable =
		    static_cast<ModControllableAudio*>(view.activeModControllableModelStack.modControllable);
		return modControllable != nullptr && modControllable->delay.syncLevel == SYNC_LEVEL_NONE;
	}
	if (which == FreqParam::MOD_FX_RATE) {
		// In GRAIN mode the rate feeds the granular engine, not a cyclic LFO, so a Hz sweep
		// reading would be meaningless. All mod controllables are ModControllableAudio.
		auto* modControllable =
		    static_cast<ModControllableAudio*>(view.activeModControllableModelStack.modControllable);
		return modControllable != nullptr && modControllable->modFXType_ != ModFXType::GRAIN;
	}
	if (which == FreqParam::ARP_RATE) {
		Clip* clip = getCurrentClip();
		if (clip == nullptr || clip->type != ClipType::INSTRUMENT) {
			return false;
		}
		auto* instrumentClip = (InstrumentClip*)clip;
		ArpeggiatorSettings* arpSettings;
		if (clip->output->type == OutputType::KIT && kind == params::Kind::PATCHED) {
			// Kit row: the selected drum's arp
			Drum* drum = ((Kit*)clip->output)->selectedDrum;
			arpSettings = (drum != nullptr) ? &drum->arpSettings : nullptr;
		}
		else { // synth / MIDI / CV, and kit-global (Kit::getArpSettings resolves to the clip's too)
			arpSettings = &instrumentClip->arpSettings;
		}
		return arpSettings != nullptr && arpSettings->syncLevel == SYNC_LEVEL_NONE;
	}
	return true;
}

// Float mirror of the firmware's own value chains, display only: getExp/paramNeutralValues
// (util/functions.cpp), patched preset scaling by paramRanges (modulation/patch/patcher.cpp),
// unpatched cableToExpParamShortcut (>>2), the dumb envelope hack (attack sign flip,
// decay/release via lookupReleaseRate), EQ one-pole setup (mod_controllable_audio.cpp).
float computeValue(FreqParam which, float paramValue, Unit& unit) {
	unit = Unit::HZ;

	// getExp adjustment per raw param unit: default patched paramRange 2^30 and the unpatched
	// >>2 shortcut are both value/4; exceptions below
	float adjustment = paramValue * 0.25f;
	float neutral;
	switch (which) {
	case FreqParam::LPF_PATCHED: // paramRanges[LOCAL_LPF_FREQ] = 2^29 * 1.4
		adjustment = paramValue * (536870912.0f * 1.4f / 4294967296.0f);
		neutral = 2000000.0f;
		break;
	case FreqParam::HPF_PATCHED:
	case FreqParam::HPF_GLOBAL:
		neutral = 2672947.0f;
		break;
	case FreqParam::LPF_GLOBAL:
		neutral = 2000000.0f;
		break;
	case FreqParam::BASS: // (value >> 5) * 6
		adjustment = paramValue * (6.0f / 32.0f);
		neutral = 120000000.0f;
		break;
	case FreqParam::TREBLE:
		adjustment = paramValue * (6.0f / 32.0f);
		neutral = 700000000.0f;
		break;
	case FreqParam::EQ_GAIN: {
		// Bass/treble boost: positive = raw/2 + 2^30 gets squared into the shelf-band amplitude
		// gain (positive/2^30)^2 (mod_controllable_audio.cpp bassAmount/trebleAmount + the <<3
		// add-back in doEQ): unity at 25, +12 dB at 50, band removed entirely at 0.
		unit = Unit::DECIBELS;
		float positive = paramValue * 0.5f + 1073741824.0f;
		if (positive < 1.0f) {
			return -1000.0f; // gain 0: -inf dB
		}
		return 40.0f * std::log10(positive / 1073741824.0f);
	}
	case FreqParam::LFO_RATE:
	case FreqParam::MOD_FX_RATE:
		neutral = 121739.0f;
		break;
	case FreqParam::ARP_RATE:
		neutral = (float)kMaxSampleValue;
		break;
	case FreqParam::ENV_ATTACK: // paramRanges = 2^29 * 1.5; the dumb envelope hack negates
		adjustment = -paramValue * (536870912.0f * 1.5f / 4294967296.0f);
		neutral = 4096.0f;
		break;
	case FreqParam::DELAY_RATE_PATCHED:
	case FreqParam::DELAY_RATE_GLOBAL: {
		// Tape delay: one loop = 16384 * 2^24 / rate samples, clamped to [1, 88200]
		// (dsp/delay/delay_buffer.cpp getIdealBufferSizeFromRate); patched preset is scaled by
		// paramRanges[GLOBAL_DELAY_RATE] = 2^29, unpatched by the >>2 shortcut
		float factor = (which == FreqParam::DELAY_RATE_PATCHED) ? (536870912.0f / 4294967296.0f) : 0.25f;
		float rate = std::min((float)kMaxSampleValue * std::exp2(paramValue * factor / 67108864.0f), 2147483647.0f);
		float samples = std::clamp(274877906944.0f / rate, 1.0f, 88200.0f);
		unit = Unit::SECONDS;
		return samples / (float)kSampleRate;
	}
	case FreqParam::DELAY_LPF:
	case FreqParam::DELAY_HPF: {
		// Delay feedback filters (Delay::setFeedbackFilters): min * 100^position over the param's range, LPF from
		// 200 Hz, HPF from 20 Hz. Each end is off, shown as the end of the sweep
		float position = (paramValue + 2147483648.0f) / 4294967296.0f;
		float minHz = (which == FreqParam::DELAY_LPF) ? 200.0f : 20.0f;
		return minHz * std::pow(100.0f, position);
	}
	case FreqParam::MB_LOW_CROSSOVER:
		// DOTT crossovers (mod_controllable_audio.cpp applyMultibandCompressorParams):
		// freq = min * (max/min)^(value/2^31); both ranges span 40x (50-2000 Hz low, 200-8000 Hz
		// high), and values below zero (reachable via CC/knob) sweep on below the nominal minimum
		return 50.0f * std::pow(40.0f, paramValue / kQ31);
	case FreqParam::MB_HIGH_CROSSOVER: {
		float highHz = 200.0f * std::pow(40.0f, paramValue / kQ31);
		// The DSP keeps the high crossover at least 100 Hz above the low one, so show the
		// effective frequency, not the dialed target the clamp would override
		ParamManager* paramManager = view.activeModControllableModelStack.paramManager;
		if (paramManager != nullptr && paramManager->containsAnyParamCollectionsIncludingExpression()) {
			q31_t lowValue = paramManager->getUnpatchedValueForRender(params::UNPATCHED_MB_COMPRESSOR_LOW_CROSSOVER);
			float lowHz = 50.0f * std::pow(40.0f, (float)lowValue / kQ31);
			highHz = std::max(highHz, lowHz + 100.0f);
		}
		return highHz;
	}
	case FreqParam::MB_ATTACK:
	case FreqParam::MB_RELEASE: {
		// DOTT band envelopes (dsp/compressor/multiband.h setAttack/setRelease): ms = base +
		// (fastExp(2v/2^31) - 1) * scale, attack 0.5-96 ms, release 5-484 ms; same fastExp as the
		// DSP so this matches the menu's readout exactly
		float curve = deluge::dsp::fastExp(2.0f * paramValue / kQ31) - 1.0f;
		unit = Unit::SECONDS;
		float ms = (which == FreqParam::MB_ATTACK) ? 0.5f + curve * 15.0f : 5.0f + curve * 75.0f;
		return ms / 1000.0f;
	}
	case FreqParam::MB_BAND_LEVEL:
	case FreqParam::MB_OUTPUT_GAIN: {
		// DOTT gains (dsp/compressor/multiband.h setOutputLevel/setOutputGain): piecewise-linear
		// amplitude, lower half 0x-1x (-inf to 0 dB, unity at centre), upper half 1x-10x for band
		// levels (+20 dB) or 1x-6.31x for output gain (+16 dB). Below-zero param values flip the
		// signal's phase in the DSP; floored to -inf here rather than shown as a magnitude
		unit = Unit::DECIBELS;
		float normalized = paramValue / kQ31;
		float linear;
		if (normalized <= 0.5f) {
			linear = normalized * 2.0f;
		}
		else {
			float span = (which == FreqParam::MB_BAND_LEVEL) ? 9.0f : 5.31f;
			linear = 1.0f + (normalized - 0.5f) * 2.0f * span;
		}
		if (linear <= 0.0f) {
			return -1000.0f; // -inf dB
		}
		return 20.0f * std::log10(linear);
	}
	case FreqParam::ENV_DECAY:
	case FreqParam::ENV_RELEASE: {
		// finalValue = neutral * lookupReleaseRate(adjustment) / 2^32 (the dumb envelope hack)
		float envNeutral = (which == FreqParam::ENV_DECAY) ? 35840.0f : 71680.0f;
		auto adjInt = (int32_t)std::clamp(paramValue * 0.25f, -2147483648.0f, 2147483520.0f);
		float rate = envNeutral * ((float)lookupReleaseRate(adjInt) / 4294967296.0f);
		unit = Unit::SECONDS;
		return kEnvelopeStageLength / (std::max(rate, 1.0f) * (float)kSampleRate);
	}
	default:
		return 0.0f;
	}

	float value = std::min(neutral * std::exp2(adjustment / 67108864.0f), 2147483647.0f);
	switch (which) {
	case FreqParam::BASS:
	case FreqParam::TREBLE: { // one-pole smoothing coefficient (mod_controllable_audio.cpp)
		float coefficient = value / 4294967296.0f;
		return -std::log(1.0f - coefficient) * (float)kSampleRate / (2.0f * 3.14159265f);
	}
	case FreqParam::LFO_RATE:
	case FreqParam::MOD_FX_RATE:
		return value * kPhasePerSample;
	case FreqParam::ARP_RATE:
		return value * kArpNotesPerSample;
	case FreqParam::ENV_ATTACK:
		unit = Unit::SECONDS;
		return kEnvelopeStageLength / (std::max(value, 1.0f) * (float)kSampleRate);
	default: // filters: full-scale q31 (after <<5) maps to 20.2 kHz via the tan table
		return std::min(value * 32.0f, kQ31) / kQ31 * kMaxFilterHz;
	}
}

void appendUnitValue(float value, Unit unit, StringBuf& buf, Style style) {
	if (unit == Unit::SECONDS) {
		char const* msSuffix = (style == Style::FULL) ? " ms" : "ms";
		char const* sSuffix = (style == Style::FULL) ? " s" : "s";
		if (value < 0.0095f) {
			buf.appendFloat(value * 1000.0f, 1, 1);
			buf.append(msSuffix);
		}
		else if (value < 0.9995f) {
			buf.appendInt((int32_t)(value * 1000.0f + 0.5f));
			buf.append(msSuffix);
		}
		else if (value < 9.95f) {
			buf.appendFloat(value, 1, 1);
			buf.append(sSuffix);
		}
		else {
			buf.appendInt((int32_t)(value + 0.5f));
			buf.append(sSuffix);
		}
		return;
	}
	if (unit == Unit::DECIBELS) {
		char const* dbSuffix = (style == Style::FULL) ? " dB" : "dB";
		if (value < -99.0f) {
			buf.append("-inf");
		}
		else {
			// Snap the tiny off-centre error at the unity detent to a clean 0.0
			float snapped = (value > -0.05f && value < 0.05f) ? 0.0f : value;
			if (snapped >= 0.05f) {
				buf.append('+');
			}
			buf.appendFloat(snapped, 1, 1);
		}
		buf.append(dbSuffix);
		return;
	}
	char const* hzSuffix = (style == Style::FULL) ? " Hz" : (style == Style::SHORT) ? "Hz" : "";
	char const* khzSuffix = (style == Style::FULL) ? " kHz" : (style == Style::SHORT) ? "kHz" : "k";
	if (value < 9.995f) {
		buf.appendFloat(value, 1, 2);
		buf.append(hzSuffix);
	}
	else if (value < 999.5f) {
		buf.appendInt((int32_t)(value + 0.5f));
		buf.append(hzSuffix);
	}
	else if (value < 9950.0f) {
		int32_t tenthsOfKhz = (int32_t)(value / 100.0f + 0.5f);
		buf.appendInt(tenthsOfKhz / 10);
		buf.append('.');
		buf.appendInt(tenthsOfKhz % 10);
		buf.append(khzSuffix);
	}
	else {
		buf.appendInt((int32_t)(value / 1000.0f + 0.5f));
		buf.append(khzSuffix);
	}
}

// AHD envelopes reuse the decay param as their hold, which runs kAhdHoldSpeedup times faster than
// a decay stage (modulation/envelope.cpp). Their release param is the decay, at the usual rate.
float stageTimeScale(FreqParam which, params::Kind kind, int32_t paramID) {
	if (which != FreqParam::ENV_DECAY || kind != params::Kind::PATCHED) {
		return 1.0f;
	}
	// Patched envelope params only exist on Sounds, so the active ModControllable is a Sound
	auto* sound = static_cast<Sound*>(view.activeModControllableModelStack.modControllable);
	int32_t e = paramID - params::LOCAL_ENV_0_DECAY;
	if (sound == nullptr || e < 0 || e >= kNumEnvelopes) {
		return 1.0f;
	}
	if (sound->envelopeConfig[e].mode == deluge::modulation::EnvelopeMode::AHD) {
		return 1.0f / (float)Envelope::kAhdHoldSpeedup;
	}
	return 1.0f;
}

void appendForParamValue(FreqParam which, float paramValue, StringBuf& buf, Style style, float timeScale = 1.0f) {
	Unit unit;
	float value = computeValue(which, paramValue, unit);
	if (unit == Unit::SECONDS) {
		value *= timeScale;
	}
	appendUnitValue(value, unit, buf, style);
}

float menuValueToParamValue(int32_t menuValue) {
	return (float)menuValue * 85899345.0f - 2147483648.0f; // computeFinalValueForStandardMenuItem
}

} // namespace

bool shouldShowHz(params::Kind kind, int32_t paramID) {
	if (!runtimeFeatureSettings.isOn(RuntimeFeatureSettingType::ShowRealUnits)) {
		return false;
	}
	FreqParam which = identify(kind, paramID);
	return which != FreqParam::NONE && isFreeRunning(which, kind, paramID);
}

void appendHzForMenuValue(params::Kind kind, int32_t paramID, int32_t menuValue, StringBuf& buf, Style style) {
	FreqParam which = identify(kind, paramID);
	appendForParamValue(which, menuValueToParamValue(menuValue), buf, style, stageTimeScale(which, kind, paramID));
}

void appendHzForKnobPos(params::Kind kind, int32_t paramID, int32_t knobPos, StringBuf& buf, Style style) {
	FreqParam which = identify(kind, paramID);
	appendForParamValue(which, (float)(knobPos - 64) * 33554432.0f, buf, style, stageTimeScale(which, kind, paramID));
}

void appendShortSuffixForMenuValue(params::Kind kind, int32_t paramID, int32_t menuValue, StringBuf& buf) {
	if (!shouldShowHz(kind, paramID)) {
		return;
	}
	buf.append(' ');
	appendHzForMenuValue(kind, paramID, menuValue, buf, Style::SHORT);
}

void drawMenuHzLine(params::Kind kind, int32_t paramID, int32_t menuValue) {
	if (!shouldShowHz(kind, paramID)) {
		return;
	}
	DEF_STACK_STRING_BUF(hzText, 12);
	appendHzForMenuValue(kind, paramID, menuValue, hzText);
	// Sits in the free band between the big value (ends y=28) and the horizontal bar (y=35)
	deluge::hid::display::OLED::main.drawStringCentred(hzText.c_str(), 28 + OLED_MAIN_TOPMOST_PIXEL, kTextSpacingX,
	                                                   kTextSizeYUpdated);
}

bool drawCompactHz(params::Kind kind, int32_t paramID, int32_t menuValue, int32_t startX, int32_t yPixel,
                   int32_t width) {
	if (!shouldShowHz(kind, paramID)) {
		return false;
	}
	DEF_STACK_STRING_BUF(hzText, 8);
	appendHzForMenuValue(kind, paramID, menuValue, hzText, Style::COMPACT);
	deluge::hid::display::OLED::main.drawStringCentered(hzText.c_str(), startX, yPixel, kTextTitleSpacingX,
	                                                    kTextTitleSizeY, width);
	return true;
}

static float sidechainStageSeconds(bool isRelease, int32_t menuValue) {
	int32_t index = std::clamp<int32_t>(menuValue, 0, 50);
	// getParamFromUserValue: attack = attackRateTable[v]*4, release = releaseRateTable[v]*8;
	// stages complete at 2^23 pos units (modulation/sidechain/sidechain.cpp render)
	float rate = isRelease ? (float)releaseRateTable[index] * 8.0f : (float)attackRateTable[index] * 4.0f;
	return kEnvelopeStageLength / (std::max(rate, 1.0f) * (float)kSampleRate);
}

static bool sidechainShowsTime(SideChain& sidechain) {
	return runtimeFeatureSettings.isOn(RuntimeFeatureSettingType::ShowRealUnits)
	       && sidechain.syncLevel == SYNC_LEVEL_NONE;
}

void drawMenuSidechainTimeLine(SideChain& sidechain, bool isRelease, int32_t menuValue) {
	if (!sidechainShowsTime(sidechain)) {
		return;
	}
	DEF_STACK_STRING_BUF(text, 12);
	appendUnitValue(sidechainStageSeconds(isRelease, menuValue), Unit::SECONDS, text, Style::FULL);
	// The sidechain menus use the plain huge-digits layout (no bar): digits end at y=38
	deluge::hid::display::OLED::main.drawStringCentred(text.c_str(), 40 + OLED_MAIN_TOPMOST_PIXEL, kTextSpacingX,
	                                                   kTextSizeYUpdated);
}

void appendSidechainTimeSuffix(SideChain& sidechain, bool isRelease, int32_t menuValue, StringBuf& buf) {
	if (!sidechainShowsTime(sidechain)) {
		return;
	}
	buf.append(' ');
	appendUnitValue(sidechainStageSeconds(isRelease, menuValue), Unit::SECONDS, buf, Style::SHORT);
}

} // namespace deluge::gui::param_freq_display
