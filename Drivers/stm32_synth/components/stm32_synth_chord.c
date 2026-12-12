/*
 * stm32_synth_chord.c
 *
 *  Created on: Feb 11, 2024
 *      Author: k-omura
 */

#include <stdint.h>

#include "stm32_synth.h"
#include "components/stm32_synth_component.h"
#include "components/stm32_synth_midi.h"
#include "components/stm32_synth_fastmath.h"

//
#define STM32SYNTH_COMPONENT_CHORD_DISABLEDNN 0xFFFF //!< if note num is this, chord is disabled

#ifdef STM32SYNTH_I2S
#define STM32SYNTH_CHORD_BASE_AMP_SHIFT 6 //!< if I2S, 6bit shift to use whole range of amp. (12bit->6bit, 16bit->10bit)
#else
#define STM32SYNTH_CHORD_BASE_AMP_SHIFT 7 //!< if not I2S, 7bit shift to use whole range of amp. (12bit->5bit)
#endif
#define STM32SYNTH_CHORD_BASE_AMP (STM32SYNTH_GND_LEVEL >> STM32SYNTH_CHORD_BASE_AMP_SHIFT)              //!< base amp for chord, shift to use whole range of amp. (12bit->5bit)
#define STM32SYNTH_CHORD_DISTORTION_SHIFT (STM32SYNTH_AMP_MAX_BIT - STM32SYNTH_CHORD_BASE_AMP_SHIFT - 7) //!< distortion shift, 7bit for distortion curve (127->7bit)
#define STM32SYNTH_CHORD_RAMP_SAMPLES (STM32SYNTH_SAMPLE_FREQ / 250U)                                    //!< number of samples for chord gain ramp
#define STM32SYNTH_CHORD_GAIN_RAMP_SAMPLES (STM32SYNTH_SAMPLE_FREQ / 1000U)                              //!< number of samples for chord gain transition
#define STM32SYNTH_ADSR_RELEASE_END (0.1353352832f)                                                      //!< exp(-2), the endpoint of the release curve
#define STM32SYNTH_ADSR_RELEASE_SCALE (1.1565176427f)                                                    //!< 1 / (1 - exp(-2))

#if (STM32SYNTH_CHORD_RAMP_SAMPLES < 2) || (STM32SYNTH_CHORD_RAMP_SAMPLES > STM32SYNTH_HALF_NUM_SAMPLING)
#error "Chord gain ramp must fit within one audio block"
#endif
#if (STM32SYNTH_CHORD_GAIN_RAMP_SAMPLES < 2) || (STM32SYNTH_CHORD_GAIN_RAMP_SAMPLES > STM32SYNTH_HALF_NUM_SAMPLING)
#error "Chord gain transition must fit within one audio block"
#endif

#define STM32SYNTH_CHORD_DRUM_TYPE_SIN (0b00000001)   //!< if this bit is 1, add sine wave to drum chord
#define STM32SYNTH_CHORD_DRUM_TYPE_SQU (0b00000010)   //!< if this bit is 1, add square wave to drum chord
#define STM32SYNTH_CHORD_DRUM_TYPE_TRI (0b00000100)   //!< if this bit is 1, add triangle wave to drum chord
#define STM32SYNTH_CHORD_DRUM_TYPE_NOISE (0b00001000) //!< if this bit is 1, add noise to drum chord

// private functions
#ifdef STM32SYNTH_I2S
stm32synth_res_t stm32synth_chord_updateChord(stm32synth_config_t *_config, stm32synth_chord_t *_configChord, q15_t *_pbuffL, q15_t *_pbuffR);
#else
stm32synth_res_t stm32synth_chord_updateChord(stm32synth_config_t *_config, stm32synth_chord_t *_configChord, q15_t *_pbuff);
#endif
stm32synth_res_t stm32synth_chord_adsrCurve(stm32synth_config_t *_config, stm32synth_chord_t *_configChord, float32_t *_amp);
stm32synth_res_t stm32synth_chord_envelope(stm32synth_config_envelopec_t *_envelopec, uint32_t *_envelopeCount, int16_t *_outval);
static void stm32synth_chord_fadeIn(q15_t *_buffer);
static void stm32synth_chord_smoothGain(const q15_t *_input, q15_t *_output, q15_t _previousFract, int8_t _previousShift);

stm32synth_res_t stm32synth_chord_renderwave(stm32synth_config_t *_config, stm32synth_chord_t *_configChord, q15_t *_chordBuff, uint16_t _nn, stm32synth_waveformnum_t _wnum, uint8_t _waveformType);
stm32synth_res_t stm32synth_chord_addnoise(stm32synth_config_t *_config, float32_t _amp, q15_t *_chordBuff);
float32_t stm32synth_chord_exp_neg2_ratio(uint32_t _count, uint32_t _time_ms);

// private variables
static stm32synth_chord_t chords[STM32SYNTH_MAX_CHORD];

#ifndef STM32SYNTH_DRUM_TESTMODE
static const stm32synth_config_drum_t drumConfigList[STM32SYNTH_DRUMCHORD_NUMBER];
#else
static stm32synth_config_drum_t drumConfigList[STM32SYNTH_DRUMCHORD_NUMBER];
#endif /* STM32SYNTH_DRUM_TESTMODE */

#ifdef STM32SYNTH_SIN_CORDIC
// CORDIC instance, config
static CORDIC_HandleTypeDef *cordicHW;
#else
// sine look up table
static const q15_t sine_lut[1024]; //!< sine look up table 1024 samples for one cycle, full range of q15_t (0 to 32767 to -32768 to 0)
#endif /* STM32SYNTH_SIN_CORDIC */

static const float32_t exp_neg2_table[257]; //!< exp(-2 * x) table for x=0 to 1, 256 steps, used for ADSR curve

// Audio rendering is serialized by the DMA half/full callbacks, so these buffers can be shared.
static q15_t chordScratch[STM32SYNTH_HALF_NUM_SAMPLING];
static q15_t tempScratch[STM32SYNTH_HALF_NUM_SAMPLING];
#ifdef STM32SYNTH_REVERB
static uint8_t reverbReadIndex;
#endif /* STM32SYNTH_REVERB */

/**
 * @brief Test the chord component by generating a test chord and sending it to the synthesizer.
 *
 * @param _config
 * @return stm32synth_res_t
 */
stm32synth_res_t stm32synth_component_testChord(stm32synth_config_t *_config)
{
    stm32synth_res_t res = STM32SYNTH_RES_OK;

    stm32synth_chord_t testChord;

    // test para
    testChord.channel = 0;
    testChord.noteNum[0] = 72 << 8;
    testChord.velocity = 10;

    stm32synth_component_noteonChord(_config, &testChord);

    return res;
}

/**
 * @brief Initialize the chord component by setting up the chord structures and drum configurations.
 *
 * @return stm32synth_res_t
 */
stm32synth_res_t stm32synth_component_initChord()
{
    stm32synth_res_t res = STM32SYNTH_RES_OK;

    for (uint8_t cc = 0; cc < STM32SYNTH_MAX_CHORD; cc++)
    {
        chords[cc].rad[STM32SYNTH_WAVEFORM_0] = 0;
        chords[cc].rad[STM32SYNTH_WAVEFORM_1] = 0;
        chords[cc].noteNum[0] = STM32SYNTH_COMPONENT_CHORD_DISABLEDNN;
        chords[cc].adsr.count = 0;
        chords[cc].adsr.state = STM32SYNTH_ADSRSTATE_WAIT;
        chords[cc].envelope.volume = 0;
        chords[cc].envelope.freq = 0;
#ifdef STM32SYNTH_FILTER
        chords[cc].envelope.cutoff = 0;

#ifdef STM32SYNTH_FILT_CMSIS
        stm32synth_component_initFilter(&chords[cc].lpf);
        stm32synth_component_initFilter(&chords[cc].hpf);
#endif /* STM32SYNTH_FILT_CMSIS */

        if (chords[cc].channel != STM32SYNTH_MIDINN_DRUMCH)
        {
            chords[cc].lpf.para.q_factor = 0.8f;
            chords[cc].hpf.para.q_factor = 0.8f;
            chords[cc].lpf.para.cutoff_freq_nn.absolute = 127 << 8;
            chords[cc].hpf.para.cutoff_freq_nn.absolute = 127 << 8;
            stm32synth_component_updateLPF(&chords[cc].lpf, 0);
            stm32synth_component_updateHPF(&chords[cc].hpf, 0);
        }
#endif
    }

#ifdef STM32SYNTH_DRUM_TESTMODE
    stm32synth_drum_init();
#endif /* STM32SYNTH_DRUM_TESTMODE */

    return res;
}

/**
 * @brief Handle a note-on event for a chord. This function searches for an available chord slot and initializes it with the provided chord parameters.
 *
 * @param _config
 * @param _inpurChord
 * @return stm32synth_res_t
 */
stm32synth_res_t stm32synth_component_noteonChord(stm32synth_config_t *_config, stm32synth_chord_t *_inpurChord)
{
    stm32synth_res_t res = STM32SYNTH_RES_NG;

    for (uint8_t cc = 0; cc < STM32SYNTH_MAX_CHORD; cc++)
    {
        if (
            ((chords[cc].channel == _inpurChord->channel) && (chords[cc].noteNum[0] == _inpurChord->noteNum[0])) || // comment out if computational resources are sufficient.
            (chords[cc].adsr.state == STM32SYNTH_ADSRSTATE_WAIT) ||
            (_config->phonic[_inpurChord->channel] == STM32SYNTH_PHONIC_MONO) ||
            (_config->phonic[_inpurChord->channel] == STM32SYNTH_PHONIC_MONO_SUSTON))
        {
            chords[cc].channel = _inpurChord->channel;
            chords[cc].noteNum[0] = _inpurChord->noteNum[0];
            chords[cc].noteNum[1] = 0;
            chords[cc].velocity = _inpurChord->velocity;
            chords[cc].previousScaleFract[0] = chords[cc].previousScaleFract[1] = 0;
            chords[cc].previousScaleShift[0] = chords[cc].previousScaleShift[1] = 0;

            chords[cc].adsr.state = STM32SYNTH_ADSRSTATE_ATTACK;
            chords[cc].adsr.count = 0;
            chords[cc].adsr.level = 0.0f;
            chords[cc].rad[STM32SYNTH_WAVEFORM_0] = 0;
            chords[cc].rad[STM32SYNTH_WAVEFORM_1] = 0;
            chords[cc].envelope.volume = 0;
            chords[cc].envelope.freq = 0;
#ifdef STM32SYNTH_FILTER
            chords[cc].envelope.cutoff = 0;
#endif

            if (chords[cc].channel == STM32SYNTH_MIDINN_DRUMCH)
            {
                // filter
                uint8_t drumConfigIndex = (chords[cc].noteNum[0] >> 8);
                drumConfigIndex = (drumConfigIndex < STM32SYNTH_MIDINN_LOWESTDRUM) ? (STM32SYNTH_MIDINN_LOWESTDRUM) : (drumConfigIndex);
                drumConfigIndex = (STM32SYNTH_MIDINN_HIGHESTDRUM < drumConfigIndex) ? (STM32SYNTH_MIDINN_HIGHESTDRUM) : (drumConfigIndex);
                drumConfigIndex -= STM32SYNTH_MIDINN_LOWESTDRUM;
                chords[cc].noteNum[1] = drumConfigIndex;

                chords[cc].lpf.para.q_factor = drumConfigList[drumConfigIndex].lpfq;
                chords[cc].hpf.para.q_factor = drumConfigList[drumConfigIndex].hpfq;
                chords[cc].lpf.para.cutoff_freq_nn.absolute = (uint16_t)drumConfigList[drumConfigIndex].lpffc_nn << 8;
                chords[cc].hpf.para.cutoff_freq_nn.absolute = (uint16_t)drumConfigList[drumConfigIndex].hpffc_nn << 8;

                // update
                if (drumConfigList[drumConfigIndex].lpffc_nn != STM32SYNTH_MIDINN_FILTER_DISABLE)
                {
                    stm32synth_component_updateLPF(&chords[cc].lpf, 0);
                }

                if (drumConfigList[drumConfigIndex].hpffc_nn != STM32SYNTH_MIDINN_FILTER_DISABLE)
                {
                    stm32synth_component_updateHPF(&chords[cc].hpf, 0);
                }
            }
#ifdef STM32SYNTH_FILTER
#ifdef STM32SYNTH_CHORDFILTER
            else
            {
                // update filter
                if (_config->filter[_inpurChord->channel].type == STM32SYNTH_FILTERTYPE_HPF)
                {
                    chords[cc].hpf.para.q_factor = _config->filter[_inpurChord->channel].q_factor;
                    // chords[cc].hpf.para.cutoff_freq_nn.absolute = _inpurChord->noteNum[0] + (_config->filter[_inpurChord->channel].cutoff_freq_nn.relative << 6);
                    chords[cc].hpf.para.cutoff_freq_nn.absolute = _config->filter[_inpurChord->channel].cutoff_freq_nn.absolute;
                    stm32synth_component_updateHPF(&chords[cc].hpf, 0);
                }
                else
                {
                    chords[cc].lpf.para.q_factor = _config->filter[_inpurChord->channel].q_factor;
                    // chords[cc].lpf.para.cutoff_freq_nn.absolute = _inpurChord->noteNum[0] + (_config->lpf[_inpurChord->channel].cutoff_freq_nn.relative << 6);
                    chords[cc].lpf.para.cutoff_freq_nn.absolute = _config->filter[_inpurChord->channel].cutoff_freq_nn.absolute;
                    stm32synth_component_updateLPF(&chords[cc].lpf, 0);
                }
            }
#endif /* STM32SYNTH_CHORDFILTER */
#endif /* STM32SYNTH_FILTER */

            res = STM32SYNTH_RES_OK;
            break;
        }
    }

    return res;
}

/**
 * @brief Handle a note-off event for a chord. This function searches for the chord matching the provided chord parameters and sets its ADSR state to release.
 *
 * @param _config Pointer to the synthesizer configuration.
 * @param _inpurChord Pointer to the chord structure containing the note-off information.
 * @return stm32synth_res_t STM32SYNTH_RES_OK if the note-off was successfully processed, STM32SYNTH_RES_NG otherwise.
 */
stm32synth_res_t stm32synth_component_noteoffChord(stm32synth_config_t *_config, stm32synth_chord_t *_inpurChord)
{
    stm32synth_res_t res = STM32SYNTH_RES_NG;

    for (uint8_t cc = 0; cc < STM32SYNTH_MAX_CHORD; cc++)
    {
        if (
            ((chords[cc].channel == _inpurChord->channel) && (chords[cc].noteNum[0] == _inpurChord->noteNum[0]) && (chords[cc].adsr.state < STM32SYNTH_ADSRSTATE_RELEASE)))
        {
            chords[cc].adsr.state = STM32SYNTH_ADSRSTATE_RELEASE;
            chords[cc].adsr.count = 0;

            res = STM32SYNTH_RES_OK;
            // break; //To delete with the next noteoff command if the noteoff command is not detected
        }
    }

    return res;
}

/**
 * @brief Handle a note-off event for all chords. This function sets the ADSR state of all chords to release.
 *
 * @return stm32synth_res_t STM32SYNTH_RES_OK if the note-off was successfully processed for all chords, STM32SYNTH_RES_NG otherwise.
 */
stm32synth_res_t stm32synth_component_noteoffAll()
{
    stm32synth_res_t res = STM32SYNTH_RES_OK;

    for (uint8_t cc = 0; cc < STM32SYNTH_MAX_CHORD; cc++)
    {
        if ((chords[cc].adsr.state > STM32SYNTH_ADSRSTATE_WAIT) &&
            (chords[cc].adsr.state < STM32SYNTH_ADSRSTATE_RELEASE))
        {
            chords[cc].adsr.state = STM32SYNTH_ADSRSTATE_RELEASE;
            chords[cc].adsr.count = 0;
        }
    }

    return res;
}

/**
 * @brief Disable all chords. This function sets all chord structures to a disabled state.
 *
 * @return stm32synth_res_t STM32SYNTH_RES_OK if all chords were successfully disabled, STM32SYNTH_RES_NG otherwise.
 */
stm32synth_res_t stm32synth_component_disableChordAll()
{
    stm32synth_res_t res = STM32SYNTH_RES_OK;

    for (uint8_t cc = 0; cc < STM32SYNTH_MAX_CHORD; cc++)
    {
        chords[cc].noteNum[0] = STM32SYNTH_COMPONENT_CHORD_DISABLEDNN;
        chords[cc].channel = 0;
        chords[cc].velocity = 0;
        chords[cc].rad[STM32SYNTH_WAVEFORM_0] = 0;
        chords[cc].rad[STM32SYNTH_WAVEFORM_1] = 0;
        chords[cc].adsr.count = 0;
        chords[cc].adsr.state = STM32SYNTH_ADSRSTATE_WAIT;
        chords[cc].envelope.volume = 0;
        chords[cc].envelope.freq = 0;

#ifdef STM32SYNTH_FILTER
        chords[cc].envelope.cutoff = 0;
#endif
    }

    return res;
}

/**
 * @brief Disable a specific chord. This function sets the provided chord structure to a disabled state.
 *
 * @param _configChord Pointer to the chord structure to be disabled.
 * @return stm32synth_res_t STM32SYNTH_RES_OK if the chord was successfully disabled, STM32SYNTH_RES_NG otherwise.
 */
stm32synth_res_t stm32synth_component_disableChord(stm32synth_chord_t *_configChord)
{
    stm32synth_res_t res = STM32SYNTH_RES_OK;

    _configChord->noteNum[0] = STM32SYNTH_COMPONENT_CHORD_DISABLEDNN;
    _configChord->channel = 0;
    _configChord->velocity = 0;
    _configChord->rad[STM32SYNTH_WAVEFORM_0] = 0;
    _configChord->rad[STM32SYNTH_WAVEFORM_1] = 0;
    _configChord->adsr.count = 0;
    _configChord->adsr.state = STM32SYNTH_ADSRSTATE_WAIT;
    _configChord->envelope.volume = 0;
    _configChord->envelope.freq = 0;
#ifdef STM32SYNTH_FILTER
    _configChord->envelope.cutoff = 0;
#endif

    return res;
}

/**
 * @brief Update the chord buffer. This function processes all active chords and updates the audio buffer accordingly.
 *
 * @param _config Pointer to the synthesizer configuration.
 * @param _half Indicates which half of the buffer to update (former or latter).
 * @return stm32synth_res_t STM32SYNTH_RES_OK if the buffer was successfully updated, STM32SYNTH_RES_NG otherwise.
 */
stm32synth_res_t stm32synth_component_updateBuff(stm32synth_config_t *_config, stm32synth_update_half_t _half)
{
    stm32synth_res_t res = STM32SYNTH_RES_OK;
    uint16_t lfoUpdateStatus = 0;
    int8_t shift;
    q15_t scaleFract;

#ifdef STM32SYNTH_I2S
    static arm_biquad_casd_df1_inst_q15 filterInstanceL;
    static q15_t pStateL[4];
    static arm_biquad_casd_df1_inst_q15 filterInstanceR;
    static q15_t pStateR[4];

#ifdef STM32SYNTH_REVERB
    q15_t *chordsBuffTemp = tempScratch;
#endif /* STM32SYNTH_REVERB */
    q15_t *mbuff_pL = (_half == STM32SYNTH_UPDATE_LATTER) ? (&_config->buff.back[0][STM32SYNTH_HALF_NUM_SAMPLING]) : (&_config->buff.back[0][0]);
    q15_t *mbuff_pR = (_half == STM32SYNTH_UPDATE_LATTER) ? (&_config->buff.back[1][STM32SYNTH_HALF_NUM_SAMPLING]) : (&_config->buff.back[1][0]);
    arm_fill_q15(0, mbuff_pL, STM32SYNTH_HALF_NUM_SAMPLING);
    arm_fill_q15(0, mbuff_pR, STM32SYNTH_HALF_NUM_SAMPLING);

    filterInstanceL.pState = pStateL;
    filterInstanceL.pCoeffs = _config->filter_master.instance.pCoeffs;
    filterInstanceR.pState = pStateR;
    filterInstanceR.pCoeffs = _config->filter_master.instance.pCoeffs;
#else
    // DAC back buffer pointer
    q15_t *mbuff_p = (_half == STM32SYNTH_UPDATE_LATTER) ? (_config->buff.back + STM32SYNTH_HALF_NUM_SAMPLING) : (_config->buff.back);
#endif

    // tremolo
    stm32synth_component_lfo(&_config->tre_master);

    // vivlato
    stm32synth_component_lfo(&_config->vib_master);

#ifdef STM32SYNTH_FILTER
    // wow
    stm32synth_component_lfo(&_config->wow_master);
#endif /* STM32SYNTH_FILTER */

    // update Chord
    for (uint8_t cc = 0; cc < STM32SYNTH_MAX_CHORD; cc++)
    {
        if (((chords[cc].noteNum[0] >> 8) > 127) || (chords[cc].velocity == 0))
        {
            continue;
        }

        if ((lfoUpdateStatus & (0x0001 << chords[cc].channel)) == 0)
        {
            // tremolo
            stm32synth_component_lfo(&_config->tre[chords[cc].channel]);

            // vivlato
            stm32synth_component_lfo(&_config->vib[chords[cc].channel]);

#ifdef STM32SYNTH_FILTER
#ifdef STM32SYNTH_CHORDFILTER
            // wow
            stm32synth_component_lfo(&_config->wow[chords[cc].channel]);
#endif
#endif /* STM32SYNTH_FILTER */

            lfoUpdateStatus |= (0x0001 << chords[cc].channel);
        }

        stm32synth_chord_updateChord(_config, &chords[cc], mbuff_pL, mbuff_pR);
    }

#ifdef STM32SYNTH_FILTER
    if (_config->filter_master.para.cutoff_freq_nn.absolute < (127 << 8))
    {
        // Filter update
        if (_config->filter_master.para.type == STM32SYNTH_FILTERTYPE_LSF)
        {
            stm32synth_component_updateLSF(&_config->filter_master, (int32_t)_config->wow_master.val);
        }
        else
        {
            stm32synth_component_updateLPF(&_config->filter_master, (int32_t)_config->wow_master.val);
        }

        // input filter
#ifdef STM32SYNTH_FILT_CMSIS
#ifdef STM32SYNTH_I2S
        filterInstanceL.numStages = _config->filter_master.instance.numStages;
        filterInstanceL.postShift = _config->filter_master.instance.postShift;

        filterInstanceR.numStages = _config->filter_master.instance.numStages;
        filterInstanceR.postShift = _config->filter_master.instance.postShift;

        arm_biquad_cascade_df1_fast_q15(&filterInstanceL, mbuff_pL, mbuff_pL, STM32SYNTH_HALF_NUM_SAMPLING);
        arm_biquad_cascade_df1_fast_q15(&filterInstanceR, mbuff_pR, mbuff_pR, STM32SYNTH_HALF_NUM_SAMPLING);
#else
        arm_biquad_cascade_df1_fast_q15(&_config->filter_master.instance, mbuff_p, mbuff_p, STM32SYNTH_HALF_NUM_SAMPLING);
#endif /* #ifdef STM32SYNTH_I2S */
#endif /* STM32SYNTH_FILT_CMSIS */
    }
#endif /* STM32SYNTH_FILTER */

    // Master volume & Tremolo
    stm32synth_component_f32toq15fract((1 + _config->tre_master.val), &scaleFract, &shift);
#ifdef STM32SYNTH_I2S
    arm_scale_q15(mbuff_pL, scaleFract, shift, mbuff_pL, STM32SYNTH_HALF_NUM_SAMPLING);
    arm_scale_q15(mbuff_pR, scaleFract, shift, mbuff_pR, STM32SYNTH_HALF_NUM_SAMPLING);
#else
    arm_scale_q15(mbuff_p, scaleFract, shift, mbuff_p, STM32SYNTH_HALF_NUM_SAMPLING);
#endif

    // Reverb
#ifdef STM32SYNTH_REVERB
    q15_t *reverbBuff = _config->buff.reverb[reverbReadIndex];
    if (_config->reverb.level > 0)
    {
#ifdef STM32SYNTH_I2S
        // mean of left and right channel
        arm_add_q15(mbuff_pL, mbuff_pR, chordsBuffTemp, STM32SYNTH_HALF_NUM_SAMPLING);
        arm_shift_q15(chordsBuffTemp, -1, chordsBuffTemp, STM32SYNTH_HALF_NUM_SAMPLING);

        // add reverb to left and right channel
        arm_add_q15(mbuff_pL, reverbBuff, mbuff_pL, STM32SYNTH_HALF_NUM_SAMPLING);
        arm_add_q15(mbuff_pR, reverbBuff, mbuff_pR, STM32SYNTH_HALF_NUM_SAMPLING);

        // update reverb buffer
        arm_add_q15(chordsBuffTemp, reverbBuff, chordsBuffTemp, STM32SYNTH_HALF_NUM_SAMPLING);
        arm_scale_q15(chordsBuffTemp, _config->reverb.scaleFract, _config->reverb.shift, reverbBuff, STM32SYNTH_HALF_NUM_SAMPLING);
#else
        // add reverb to buffer
        arm_add_q15(mbuff_p, reverbBuff, mbuff_p, STM32SYNTH_HALF_NUM_SAMPLING);
        // update reverb buffer
        arm_scale_q15(mbuff_p, _config->reverb.scaleFract, _config->reverb.shift, reverbBuff, STM32SYNTH_HALF_NUM_SAMPLING);
#endif /* STM32SYNTH_I2S */
        // update reverb read index
        reverbReadIndex = (reverbReadIndex < (STM32SYNTH_REVERB_NUM - 1)) ? (reverbReadIndex + 1) : 0;
    }
#endif /* STM32SYNTH_REVERB */

#ifndef STM32SYNTH_I2S
    // offset audio
    arm_offset_f32(mbuff_p, STM32SYNTH_GND_LEVEL, mbuff_p, STM32SYNTH_HALF_NUM_SAMPLING);
#endif /* STM32SYNTH_I2S */

    return res;
}

#ifdef STM32SYNTH_SIN_CORDIC
/**
 * @brief Initialize the CORDIC hardware for sine calculations.
 *
 * @param _cordicHW Pointer to the CORDIC hardware handle.
 * @return stm32synth_res_t STM32SYNTH_RES_OK if the CORDIC was successfully initialized, STM32SYNTH_RES_NG otherwise.
 */
stm32synth_res_t stm32synth_component_initCORDIC(CORDIC_HandleTypeDef *_cordicHW)
{
    stm32synth_res_t res = STM32SYNTH_RES_OK;
    cordicHW = _cordicHW;

    CORDIC_ConfigTypeDef cordicConfig;

    cordicConfig.Function = CORDIC_FUNCTION_SINE;
    cordicConfig.Precision = CORDIC_PRECISION_2CYCLES;
    cordicConfig.Scale = CORDIC_SCALE_0;
    cordicConfig.NbWrite = CORDIC_NBWRITE_1;
    cordicConfig.NbRead = CORDIC_NBREAD_1;
    cordicConfig.InSize = CORDIC_OUTSIZE_16BITS;
    cordicConfig.OutSize = CORDIC_OUTSIZE_16BITS;

    HAL_CORDIC_Configure(cordicHW, &cordicConfig);

    return res;
}
#endif /* STM32SYNTH_SIN_CORDIC */

/**
 * @brief Apply a fade-in effect to the given audio buffer.
 *
 * @param _buffer Pointer to the audio buffer to apply the fade-in effect to.
 */
static void stm32synth_chord_fadeIn(q15_t *_buffer)
{
    for (uint32_t i = 0; i < STM32SYNTH_CHORD_RAMP_SAMPLES; i++)
    {
        _buffer[i] = (q15_t)((int32_t)_buffer[i] * (int32_t)i / (int32_t)(STM32SYNTH_CHORD_RAMP_SAMPLES - 1U));
    }
}

/**
 * @brief Smoothly apply gain transition to the output buffer based on the previous gain fraction and shift.
 *
 * @param _input Pointer to the input audio buffer.
 * @param _output Pointer to the output audio buffer.
 * @param _previousFract Previous gain fraction.
 * @param _previousShift Previous gain shift.
 */
static void stm32synth_chord_smoothGain(const q15_t *_input, q15_t *_output, q15_t _previousFract, int8_t _previousShift)
{
    q15_t previous[STM32SYNTH_CHORD_GAIN_RAMP_SAMPLES];
    arm_scale_q15(_input, _previousFract, _previousShift, previous, STM32SYNTH_CHORD_GAIN_RAMP_SAMPLES);
    for (uint32_t i = 0; i < STM32SYNTH_CHORD_GAIN_RAMP_SAMPLES; i++)
    {
        _output[i] = (q15_t)(previous[i] + ((int32_t)_output[i] - previous[i]) * (int32_t)i / (int32_t)(STM32SYNTH_CHORD_GAIN_RAMP_SAMPLES - 1U));
    }
}

//--------------------------------------------------------------------------------------------------------
#ifdef STM32SYNTH_I2S
/**
 * @brief Update the chord. This function processes the specified chord and updates the audio buffer accordingly.
 *
 * @param _config Pointer to the synthesizer configuration.
 * @param _configChord Pointer to the chord structure to be updated.
 * @param _pbuffL Pointer to the left audio buffer (only used if STM32SYNTH_I2S is defined).
 * @param _pbuffR Pointer to the right audio buffer (only used if STM32SYNTH_I2S is defined).
 * @param _pbuff Pointer to the audio buffer (only used if STM32SYNTH_I2S is not defined).
 * @return stm32synth_res_t STM32SYNTH_RES_OK if the chord was successfully updated, STM32SYNTH_RES_NG otherwise.
 */
stm32synth_res_t stm32synth_chord_updateChord(stm32synth_config_t *_config, stm32synth_chord_t *_configChord, q15_t *_pbuffL, q15_t *_pbuffR)
#else
stm32synth_res_t stm32synth_chord_updateChord(stm32synth_config_t *_config, stm32synth_chord_t *_configChord, q15_t *_pbuff)
#endif
{
    stm32synth_res_t res = STM32SYNTH_RES_OK;

    if (_configChord->noteNum[0] > (127 << 8))
    {
        res = STM32SYNTH_RES_NG;
        return res;
    }

    q15_t *chordBuff = chordScratch;
    arm_fill_q15(0, chordBuff, STM32SYNTH_HALF_NUM_SAMPLING);
    float32_t amp = _config->volume[_configChord->channel] * _configChord->velocity;
    int8_t shift;
    q15_t scaleFract;
    int16_t distortion16;
    uint8_t fadeIn = (_configChord->channel != STM32SYNTH_MIDINN_DRUMCH) && (_configChord->adsr.state == STM32SYNTH_ADSRSTATE_ATTACK) && (_configChord->adsr.count == 0);

    // adsr
    float32_t adsr_amp = 0;
    stm32synth_chord_adsrCurve(_config, _configChord, &adsr_amp);
    amp *= adsr_amp;
    amp *= 1.0f + _config->tre[_configChord->channel].val;

    // envelope
    int16_t envelope_volume, envelope_freq_nn;
    stm32synth_chord_envelope(&(_config->envelope[_configChord->channel].volume), &(_configChord->envelope.volume), &envelope_volume);
    if (_configChord->channel == STM32SYNTH_MIDINN_DRUMCH)
    {
        stm32synth_config_envelopec_t freqenv;

        freqenv.time_ms = _config->envelope[_configChord->channel].freq.time_ms;

#ifdef STM32SYNTH_DRUM_TESTMODE
        if ((_configChord->noteNum[0] >> 8) == STM32SYNTH_MIDINN_LOWESTDRUM)
        {
            freqenv.finish_value = _config->envelope[_configChord->channel].freq.finish_value;
        }
        else
        {
#endif /* STM32SYNTH_DRUM_TESTMODE */
            freqenv.finish_value = drumConfigList[_configChord->noteNum[1]].freqenv_diff;
#ifdef STM32SYNTH_DRUM_TESTMODE
        }
#endif /* STM32SYNTH_DRUM_TESTMODE */

        stm32synth_chord_envelope(&freqenv, &(_configChord->envelope.freq), &envelope_freq_nn);
    }
    else
    {
        stm32synth_chord_envelope(&(_config->envelope[_configChord->channel].freq), &(_configChord->envelope.freq), &envelope_freq_nn);
    }
    amp *= 1.0f + envelope_volume / 64.0f;
    if (_configChord->channel == STM32SYNTH_MIDINN_DRUMCH)
    {
        amp *= drumConfigList[_configChord->noteNum[1]].output_gain;
    }

#ifdef STM32SYNTH_FILTER
#ifdef STM32SYNTH_CHORDFILTER
    int16_t envelope_cutoff;
    stm32synth_chord_envelope(&(_config->envelope[_configChord->channel].cutoff), &(_configChord->envelope.cutoff), &envelope_cutoff);
#endif /* STM32SYNTH_CHORDFILTER */
#endif /* STM32SYNTH_FILTER */

    // Convert frequency to phase
    if (_configChord->channel == STM32SYNTH_MIDINN_DRUMCH)
    {
        uint8_t drumConfigIndex = _configChord->noteNum[1];
        uint16_t drum_nn = drumConfigList[drumConfigIndex].nn;

        if (drum_nn && (drumConfigList[drumConfigIndex].waveformType & 0b00000111))
        {
            for (uint8_t ww = 0; ww < STM32SYNTH_WAVEFORM_NUM_PERCHORD; ww++)
            {
                if ((ww == 1) && ((drumConfigList[drumConfigIndex].waveformType & STM32SYNTH_CHORD_DRUM_TYPE_SQU) == 0))
                {
                    continue;
                }

                uint16_t nn = (drum_nn << 8);
                if (ww == 1)
                {
#ifdef STM32SYNTH_DRUM_TESTMODE
                    if ((_configChord->noteNum[0] >> 8) == STM32SYNTH_MIDINN_LOWESTDRUM)
                    {
                        nn += _config->waveform[_configChord->channel][ww].pitch;
                    }
                    else
                    {
#endif /* STM32SYNTH_DRUM_TESTMODE */
                        nn += drumConfigList[drumConfigIndex].pitch2;
#ifdef STM32SYNTH_DRUM_TESTMODE
                    }
#endif /* STM32SYNTH_DRUM_TESTMODE */
                }

                if (envelope_freq_nn < 0)
                {
                    int16_t inv_envelope_freq_nn = -envelope_freq_nn;
                    nn = (nn > inv_envelope_freq_nn) ? (nn - inv_envelope_freq_nn) : (0);
                }
                else
                {
                    nn = nn + envelope_freq_nn;
                    nn = (nn > STM32SYNTH_MAX_FREQ_NOTE) ? STM32SYNTH_MAX_FREQ_NOTE : nn;
                }

                stm32synth_chord_renderwave(_config, _configChord, chordBuff, nn, ww, drumConfigList[drumConfigIndex].waveformType);
            }
        }

        if (drumConfigList[drumConfigIndex].waveformType & STM32SYNTH_CHORD_DRUM_TYPE_NOISE)
        {
            stm32synth_chord_addnoise(_config, drumConfigList[drumConfigIndex].wn_amp, chordBuff);
        }

        // input filter
        if (drumConfigList[drumConfigIndex].lpffc_nn != STM32SYNTH_MIDINN_FILTER_DISABLE)
        {
#ifdef STM32SYNTH_FILT_CMSIS
            arm_biquad_cascade_df1_fast_q15(&_configChord->lpf.instance, chordBuff, chordBuff, STM32SYNTH_HALF_NUM_SAMPLING); // LPF
#endif                                                                                                                        /* STM32SYNTH_FILT_CMSIS */
        }

        if (drumConfigList[drumConfigIndex].hpffc_nn != STM32SYNTH_MIDINN_FILTER_DISABLE)
        {
#ifdef STM32SYNTH_FILT_CMSIS
            arm_biquad_cascade_df1_fast_q15(&_configChord->hpf.instance, chordBuff, chordBuff, STM32SYNTH_HALF_NUM_SAMPLING); // HPF
#endif                                                                                                                        /* STM32SYNTH_FILT_CMSIS */
        }

#ifdef STM32SYNTH_DRUM_TESTMODE
        if ((_configChord->noteNum[0] >> 8) == STM32SYNTH_MIDINN_LOWESTDRUM)
        {
            distortion16 = _config->distortion[_configChord->channel];
        }
        else
        {
#endif /* STM32SYNTH_DRUM_TESTMODE */
            distortion16 = drumConfigList[drumConfigIndex].distortion;
#ifdef STM32SYNTH_DRUM_TESTMODE
        }
#endif /* STM32SYNTH_DRUM_TESTMODE */
    }
    else
    {
        uint16_t nn[2];
        nn[1] = _configChord->noteNum[0] + _config->pitch[_configChord->channel] + _config->vib_master.val + _config->vib[_configChord->channel].val + envelope_freq_nn;
        nn[0] = nn[1] + _config->waveform[_configChord->channel][0].pitch;
        nn[1] = nn[1] + _config->waveform[_configChord->channel][1].pitch;

        for (uint8_t ww = 0; ww < STM32SYNTH_WAVEFORM_NUM_PERCHORD; ww++)
        {
            if ((_config->waveform[_configChord->channel][ww].sin_level == 0) && (_config->waveform[_configChord->channel][ww].squ_level == 0) && (_config->waveform[_configChord->channel][ww].tri_level == 0))
            {
                continue;
            }

            stm32synth_chord_renderwave(_config, _configChord, chordBuff, nn[ww], ww, STM32SYNTH_CHORD_DRUM_TYPE_SIN | STM32SYNTH_CHORD_DRUM_TYPE_SQU | STM32SYNTH_CHORD_DRUM_TYPE_TRI);
        }

#ifdef STM32SYNTH_FILTER
#ifdef STM32SYNTH_CHORDFILTER
        // if (_config->filter[_configChord->channel].cutoff_freq_nn.relative < (127 - 0x40))
        if (_config->filter[_configChord->channel].cutoff_freq_nn.absolute < (127 << 8))
        {
            // update relative
            /*
            _configChord->lpf.para.q_factor = _config->filter[_configChord->channel].q_factor;
            _configChord->lpf.para.cutoff_freq_nn.absolute = nn[0] + _config->filter[_configChord->channel].cutoff_freq_nn.relative;
            stm32synth_component_updateLPF(&_configChord->lpf, (int32_t)_config->wow[_configChord->channel].val);
            // */

            // update absolute
            //*
            if (((_config->wow[_configChord->channel].amp != 0) && (_config->wow[_configChord->channel].freq != 0)) || ((_config->envelope[_configChord->channel].cutoff.finish_value != 0) && (_config->envelope[_configChord->channel].cutoff.time_ms != 0)))
            {
                if (_config->filter[_configChord->channel].type == STM32SYNTH_FILTERTYPE_HPF)
                {
                    stm32synth_component_updateHPF(&_configChord->hpf, (int32_t)_config->wow[_configChord->channel].val + envelope_cutoff);
                }
                else
                {
                    stm32synth_component_updateLPF(&_configChord->lpf, (int32_t)_config->wow[_configChord->channel].val + envelope_cutoff);
                }
            }
            // */

#ifdef STM32SYNTH_FILT_CMSIS
            if (_config->filter[_configChord->channel].type == STM32SYNTH_FILTERTYPE_HPF)
            {
                arm_biquad_cascade_df1_fast_q15(&_configChord->hpf.instance, chordBuff, chordBuff, STM32SYNTH_HALF_NUM_SAMPLING); // Filter
            }
            else
            {
                arm_biquad_cascade_df1_fast_q15(&_configChord->lpf.instance, chordBuff, chordBuff, STM32SYNTH_HALF_NUM_SAMPLING); // Filter
            }
#endif /* STM32SYNTH_FILT_CMSIS */

#endif /* STM32SYNTH_CHORDFILTER */
#endif /* STM32SYNTH_FILTER */
        }

        distortion16 = _config->distortion[_configChord->channel];
    }

    // Distortion (Clipping)
    if (distortion16 < 128)
    {
        q15_t chordMax;
        uint32_t chordMaxIndex;
        q15_t distortion = distortion16 << STM32SYNTH_CHORD_DISTORTION_SHIFT;
        arm_absmax_q15(chordBuff, STM32SYNTH_HALF_NUM_SAMPLING, &chordMax, &chordMaxIndex);
        arm_clip_q15(chordBuff, chordBuff, -distortion, distortion, STM32SYNTH_HALF_NUM_SAMPLING);
        if (chordMax > distortion)
        {
            amp = amp * (float32_t)chordMax / (float32_t)distortion;
        }
    }

    // Add to master array
#ifdef STM32SYNTH_I2S
    q15_t *output[] = {_pbuffL, _pbuffR};
    float32_t gain[] = {amp * _config->pan[_configChord->channel].l_level,
                        amp * _config->pan[_configChord->channel].r_level};
#else
q15_t *output[] = {_pbuff};
float32_t gain[] = {amp};
#endif /* STM32SYNTH_I2S */
    q15_t *chordBuffTemp = tempScratch;
    uint8_t smoothGain = (_configChord->channel != STM32SYNTH_MIDINN_DRUMCH) &&
                         (_configChord->adsr.state != STM32SYNTH_ADSRSTATE_WAIT) && !fadeIn;
    for (uint8_t channel = 0; channel < (sizeof(output) / sizeof(output[0])); channel++)
    {
        stm32synth_component_f32toq15fract(gain[channel], &scaleFract, &shift);
        arm_scale_q15(chordBuff, scaleFract, shift, chordBuffTemp, STM32SYNTH_HALF_NUM_SAMPLING);
        if (fadeIn)
        {
            stm32synth_chord_fadeIn(chordBuffTemp);
        }
        else if (smoothGain && ((scaleFract != _configChord->previousScaleFract[channel]) || (shift != _configChord->previousScaleShift[channel])))
        {
            stm32synth_chord_smoothGain(chordBuff, chordBuffTemp, _configChord->previousScaleFract[channel], _configChord->previousScaleShift[channel]);
        }
        _configChord->previousScaleFract[channel] = scaleFract;
        _configChord->previousScaleShift[channel] = shift;
        arm_add_q15(output[channel], chordBuffTemp, output[channel], STM32SYNTH_HALF_NUM_SAMPLING);
    }

    return res;
}

/**
 * @brief Calculate the ADSR curve for a specific chord.
 *
 * @param _config Pointer to the synthesizer configuration.
 * @param _configChord Pointer to the chord structure.
 * @param _amp Pointer to the amplitude value to be updated.
 * @return stm32synth_res_t STM32SYNTH_RES_OK if the ADSR curve was successfully calculated, STM32SYNTH_RES_NG otherwise.
 */
stm32synth_res_t stm32synth_chord_adsrCurve(stm32synth_config_t *_config, stm32synth_chord_t *_configChord, float32_t *_amp)
{
    stm32synth_res_t res = STM32SYNTH_RES_OK;
    float32_t adsr_time = 0;
    int32_t adsr_time_count = 0;

    switch (_configChord->adsr.state)
    {
    case STM32SYNTH_ADSRSTATE_ATTACK:
        adsr_time_count = _config->adsr[_configChord->channel].attack_ms + 1;
        adsr_time = adsr_time_count;
        break;
    case STM32SYNTH_ADSRSTATE_DECAY:
        adsr_time_count = _config->adsr[_configChord->channel].decay_ms;
        adsr_time = adsr_time_count;
        break;
    case STM32SYNTH_ADSRSTATE_SUSTAIN:
    {
        *_amp = 1.0f;
        _configChord->adsr.level = *_amp;
        if ((_config->phonic[_configChord->channel] != STM32SYNTH_PHONIC_POLY_SUSTON) && (_config->phonic[_configChord->channel] != STM32SYNTH_PHONIC_MONO_SUSTON))
        {
            _configChord->adsr.state = STM32SYNTH_ADSRSTATE_RELEASE;
            _configChord->adsr.count = 0;
        }
        return res;
    }
    case STM32SYNTH_ADSRSTATE_RELEASE:
        adsr_time_count = _config->adsr[_configChord->channel].release_ms;
        adsr_time = adsr_time_count;
        break;
    default:
        *_amp = 0;
        res = STM32SYNTH_RES_NG;
        break;
    }

    _configChord->adsr.count += (1000 * STM32SYNTH_HALF_NUM_SAMPLING) / STM32SYNTH_SAMPLE_FREQ;
    if (_configChord->adsr.count >= adsr_time_count)
    {
        if (_configChord->adsr.state == STM32SYNTH_ADSRSTATE_RELEASE)
        {
            _configChord->adsr.state = STM32SYNTH_ADSRSTATE_DONE;
            *_amp = 0.0f;
            stm32synth_component_disableChord(_configChord);
            res = STM32SYNTH_RES_NG;
            return res;
        }

        _configChord->adsr.count = 0;
        _configChord->adsr.state++;
    }

    if (adsr_time <= 0.0f)
    {
        *_amp = 0.0f;
    }
    else
    {
        //*_amp = stm32synth_fast_exp10f(-2.0f * (float32_t)_configChord->adsr.count / adsr_time);
        uint32_t count = (uint32_t)_configChord->adsr.count;
        if (_configChord->adsr.state == STM32SYNTH_ADSRSTATE_RELEASE)
        {
            count -= (1000 * STM32SYNTH_HALF_NUM_SAMPLING) / STM32SYNTH_SAMPLE_FREQ;
        }
        *_amp = stm32synth_chord_exp_neg2_ratio(count, (uint32_t)adsr_time_count);
    }

    switch (_configChord->adsr.state)
    {
    case STM32SYNTH_ADSRSTATE_ATTACK:
        *_amp = _config->adsr[_configChord->channel].attack_level * (1.0f - (*_amp));
        break;
    case STM32SYNTH_ADSRSTATE_DECAY:
        *_amp = 1.0f + ((_config->adsr[_configChord->channel].attack_level - 1.0f) * (*_amp));
        break;
    case STM32SYNTH_ADSRSTATE_SUSTAIN:
        *_amp = 1.0f;
        break;
    case STM32SYNTH_ADSRSTATE_RELEASE:
        // Normalize exp(-2*x) to reach zero at the end of release.
        *_amp = _configChord->adsr.level * ((*_amp - STM32SYNTH_ADSR_RELEASE_END) * STM32SYNTH_ADSR_RELEASE_SCALE);
        break;
    case STM32SYNTH_ADSRSTATE_DONE:
    default:
        *_amp = 0.0f;
        stm32synth_component_disableChord(_configChord);
        res = STM32SYNTH_RES_NG;
        break;
    }

    if (_configChord->adsr.state < STM32SYNTH_ADSRSTATE_RELEASE)
    {
        _configChord->adsr.level = *_amp;
    }
    return res;
}

/**
 * @brief Calculate the envelope for a specific chord.
 *
 * @param _envelopec Pointer to the envelope configuration.
 * @param _envelopeCount Pointer to the current envelope count.
 * @param _outval Pointer to the output value to be updated.
 * @return stm32synth_res_t STM32SYNTH_RES_OK if the envelope was successfully calculated, STM32SYNTH_RES_NG otherwise.
 */
stm32synth_res_t stm32synth_chord_envelope(stm32synth_config_envelopec_t *_envelopec, uint32_t *_envelopeCount, int16_t *_outval)
{
    stm32synth_res_t res = STM32SYNTH_RES_OK;

    if (_envelopec->finish_value == 0)
    {
        (*_outval) = 0;
        return STM32SYNTH_RES_NG;
    }

    if ((*_envelopeCount) > _envelopec->time_ms)
    {
        (*_outval) = _envelopec->finish_value;
        return STM32SYNTH_RES_OK;
    }

    (*_envelopeCount) += (1000 * STM32SYNTH_HALF_NUM_SAMPLING) / STM32SYNTH_SAMPLE_FREQ;
    //(*_outval) = _envelopec->finish_value + (int16_t)((float32_t)(-_envelopec->finish_value) * stm32synth_fast_exp10f(-2.0f * (float32_t)(*_envelopeCount) / (float32_t)_envelopec->time_ms));
    (*_outval) = _envelopec->finish_value + (int16_t)((float32_t)(-_envelopec->finish_value) * stm32synth_chord_exp_neg2_ratio(*_envelopeCount, (uint32_t)_envelopec->time_ms));

    return res;
}

/**
 * @brief Render a waveform for a specific chord.
 *
 * @param _config Pointer to the synthesizer configuration.
 * @param _configChord Pointer to the chord structure.
 * @param _chordBuff Pointer to the buffer where the rendered waveform will be stored.
 * @param _nn The note number for the waveform.
 * @param _wnum The waveform number (index) to render.
 * @param _waveformType The type of waveform to render (sine, square, triangle).
 * @return stm32synth_res_t STM32SYNTH_RES_OK if the waveform was successfully rendered, STM32SYNTH_RES_NG otherwise.
 */
stm32synth_res_t stm32synth_chord_renderwave(stm32synth_config_t *_config, stm32synth_chord_t *_configChord, q15_t *_chordBuff, uint16_t _nn, stm32synth_waveformnum_t _wnum, uint8_t _waveformType)
{
    stm32synth_res_t res = STM32SYNTH_RES_OK;
    stm32synth_config_waveform_t *waveform = &_config->waveform[_configChord->channel][_wnum];
    float32_t freq = STM32SYNTH_TUNING * stm32synth_fast_exp2f(((float32_t)_nn / 3072.0f) - 5.75f);
    uint16_t phase = (uint16_t)_configChord->rad[_wnum];
    uint16_t deltaPhase = (uint16_t)(q15_t)(freq * (STM32SYNTH_Q15_MAX << 1) / STM32SYNTH_SAMPLE_FREQ);

    // init sine waveform parameters
    uint8_t sineEnabled = ((_waveformType & STM32SYNTH_CHORD_DRUM_TYPE_SIN) != 0U) && (waveform->sin_level >= 0.05f);
    q15_t sineScaleFract = 0;
    int8_t sineShift = 0;

    // init square waveform parameters
    uint8_t squareEnabled = ((_waveformType & STM32SYNTH_CHORD_DRUM_TYPE_SQU) != 0U) && (waveform->squ_level >= 0.05f) && (waveform->squ_duty > 0.0f) && (waveform->squ_duty < 1.0f);
    q15_t squareLevel = 0;
    q15_t squareDutyPhase = 0;

    // init triangle waveform parameters
    uint8_t triangleEnabled = ((_waveformType & STM32SYNTH_CHORD_DRUM_TYPE_TRI) != 0U) && (waveform->tri_level >= 0.05f) && (waveform->tri_peak >= 0.0f) && (waveform->tri_peak <= 1.0f);
    int32_t trianglePeakPoint = 0;
    int32_t trianglePeakPhase = 0;
    int32_t triangleUpperOffset = 0;
    int32_t triangleUpperSlopeQ15 = 0;
    int32_t triangleLowerSlopeQ15 = 0;

    // prepare for sine waveform
    if (sineEnabled != 0U)
    {
        stm32synth_component_f32toq15fract(waveform->sin_level / (float32_t)(1 << (STM32SYNTH_CHORD_BASE_AMP_SHIFT - 1)), &sineScaleFract, &sineShift);

#ifdef STM32SYNTH_SIN_CORDIC
        cordicHW->Instance->WDATA = (int32_t)((q15_t)phase << 16);
#endif /* STM32SYNTH_SIN_CORDIC */
    }
    // prepare for square waveform
    if (squareEnabled != 0U)
    {
        int32_t dutyHighRad = (int32_t)(waveform->squ_duty * STM32SYNTH_Q15_MAX);
        squareLevel = (q15_t)((float32_t)STM32SYNTH_CHORD_BASE_AMP * waveform->squ_level);
        squareDutyPhase = (q15_t)(2 * dutyHighRad - STM32SYNTH_Q15_MAX);
    }
    // prepare for triangle waveform
    if (triangleEnabled != 0U)
    {
        float32_t peakPoint = waveform->tri_peak * (float32_t)STM32SYNTH_Q15_MAX;
        float32_t amplitude = waveform->tri_level * (float32_t)STM32SYNTH_CHORD_BASE_AMP;
        trianglePeakPoint = (int32_t)peakPoint;
        trianglePeakPhase = (trianglePeakPoint << 1) - STM32SYNTH_Q15_MAX;
        triangleUpperOffset = STM32SYNTH_Q15_MAX - trianglePeakPoint;
        if (trianglePeakPoint == 0)
        {
            trianglePeakPhase = INT32_MIN;
            triangleLowerSlopeQ15 = (int32_t)(amplitude * 32768.0f / (float32_t)STM32SYNTH_Q15_MAX);
        }
        else if (triangleUpperOffset == 0)
        {
            trianglePeakPhase = INT32_MAX;
            triangleUpperSlopeQ15 = (int32_t)(amplitude * 32768.0f / (float32_t)STM32SYNTH_Q15_MAX);
        }
        else
        {
            triangleUpperSlopeQ15 = (int32_t)(amplitude * 32768.0f / (float32_t)trianglePeakPoint);
            triangleLowerSlopeQ15 = (int32_t)(amplitude * 32768.0f / (float32_t)triangleUpperOffset);
        }
    }

    // Render waveforms
    for (uint16_t t = 0; t < STM32SYNTH_HALF_NUM_SAMPLING; t++)
    {
        q15_t chordSample = _chordBuff[t];

        // Add sine waveform
        if (sineEnabled != 0U)
        {
#ifdef STM32SYNTH_SIN_CORDIC
            if (t < (STM32SYNTH_HALF_NUM_SAMPLING - 1U))
            {
                uint16_t nextPhase = phase + deltaPhase;
                cordicHW->Instance->WDATA = (int32_t)((q15_t)nextPhase << 16);
            }

            q15_t sineSample = (q15_t)(cordicHW->Instance->RDATA & 0x0000FFFFU);
#else
            uint16_t index = phase >> 6;
            uint16_t fraction = phase & 0x3FU;
            int32_t v0 = sine_lut[index];
            int32_t v1 = sine_lut[(index + 1U) & 0x03FFU];
            q15_t sineSample = (q15_t)(v0 + (((v1 - v0) * (int32_t)fraction) >> 6));
#endif /* STM32SYNTH_SIN_CORDIC */
            sineSample = (q15_t)(((q31_t)sineSample * sineScaleFract) >> (15 - sineShift));
            chordSample += sineSample;
        }

        // Add square waveform
        if (squareEnabled != 0U)
        {
            chordSample += ((q15_t)phase < squareDutyPhase) ? squareLevel : -squareLevel;
        }

        // Add triangle waveform
        if (triangleEnabled != 0U)
        {
            int32_t signedPhase = (q15_t)phase;
            q15_t triangleSample = (signedPhase < trianglePeakPhase) ? (q15_t)((triangleUpperSlopeQ15 * (signedPhase + triangleUpperOffset)) >> 15) : (q15_t)((triangleLowerSlopeQ15 * (trianglePeakPoint - signedPhase)) >> 15);
            chordSample += triangleSample;
        }

        _chordBuff[t] = chordSample;
        phase += deltaPhase;
    }

    _configChord->rad[_wnum] = (q15_t)phase;

    return res;
}

/**
 * @brief Add noise to the chord buffer.
 *
 * @param _config Pointer to the synthesizer configuration.
 * @param _amp Amplitude of the noise.
 * @param _chordBuff Pointer to the chord buffer to be updated.
 * @return stm32synth_res_t STM32SYNTH_RES_OK if the noise was successfully added, STM32SYNTH_RES_NG otherwise.
 */
stm32synth_res_t stm32synth_chord_addnoise(stm32synth_config_t *_config, float32_t _amp, q15_t *_chordBuff)
{
    stm32synth_res_t res = STM32SYNTH_RES_OK;

    q15_t *buff = tempScratch;

    // scale
    float32_t scale = _amp * 0.007f;
    int8_t shift;
    q15_t scaleFract;
    stm32synth_component_f32toq15fract(scale, &scaleFract, &shift);

    // lightweight rand: xorshift32
    static uint32_t xs_state = 0;
    if (xs_state == 0)
    {
        xs_state = 0xA5A5A5A5u; // seed
    }

    for (uint16_t t = 0; t < STM32SYNTH_HALF_NUM_SAMPLING; t += 2)
    {
        // xorshift32 -- 3 xor/shift ops
        xs_state ^= xs_state << 13;
        xs_state ^= xs_state >> 17;
        xs_state ^= xs_state << 5;

        uint16_t lo = (uint16_t)(xs_state & 0xFFFFu);
        uint16_t hi = (uint16_t)(xs_state >> 16);

        buff[t] = (q15_t)(*(int16_t *)&lo);
        buff[t + 1] = (q15_t)(*(int16_t *)&hi);
    }

    arm_scale_q15(buff, scaleFract, shift, buff, STM32SYNTH_HALF_NUM_SAMPLING);
    arm_add_q15(_chordBuff, buff, _chordBuff, STM32SYNTH_HALF_NUM_SAMPLING);

    return res;
}

/**
 * @brief Calculate the exponential decay ratio for ADSR envelope using a precomputed table and linear interpolation.
 *
 * @param _count
 * @param _time_ms
 * @return float32_t
 */
float32_t stm32synth_chord_exp_neg2_ratio(uint32_t _count, uint32_t _time_ms)
{
    if ((_time_ms == 0u) || (_count == 0u))
    {
        return 1.0f;
    }

    if (_count >= _time_ms)
    {
        return exp_neg2_table[256];
    }

    uint32_t position_q8 = (_count << 16) / _time_ms;
    uint32_t idx = position_q8 >> 8;
    if (idx >= 256u)
    {
        return exp_neg2_table[256];
    }

    uint32_t next = idx + 1u;
    float32_t ratio = (float32_t)(position_q8 & 0xFFu) * 0.00390625f; // 0.00390625f = 1.0f / 256.0f
    return exp_neg2_table[idx] + (exp_neg2_table[next] - exp_neg2_table[idx]) * ratio;
}

#ifdef STM32SYNTH_DRUM_TESTMODE
/**
 * @brief Change the drum configuration to test mode.
 *
 * @param _midiCC MIDI control change number.
 * @param _val Value to set for the specified MIDI control change.
 * @return stm32synth_res_t STM32SYNTH_RES_OK if the configuration was successfully changed, STM32SYNTH_RES_NG otherwise.
 */
stm32synth_res_t stm32synth_drum_change_to_test(uint8_t _midiCC, uint8_t _val)
{
    stm32synth_res_t res = STM32SYNTH_RES_OK;

    switch (_midiCC)
    {
    case STM32SYNTH_MIDICC_USER_DRUM_NN:
        drumConfigList[0].nn = _val;
        break;

    case STM32SYNTH_MIDICC_USER_DRUM_TYPE:
        drumConfigList[0].waveformType = _val;
        break;

    case STM32SYNTH_MIDICC_USER_DRUM_LPF_FCNN:
        drumConfigList[0].lpffc_nn = (_val == 127) ? (STM32SYNTH_MIDINN_FILTER_DISABLE) : (_val);
        break;

    case STM32SYNTH_MIDICC_USER_DRUM_HPF_FCNN:
        drumConfigList[0].hpffc_nn = (_val == 0) ? (STM32SYNTH_MIDINN_FILTER_DISABLE) : (_val);
        break;

    case STM32SYNTH_MIDICC_USER_DRUM_LPF_Q:
        drumConfigList[0].lpfq = ((float32_t)_val / 127.0f) * 2.0f;
        break;

    case STM32SYNTH_MIDICC_USER_DRUM_HPF_Q:
        drumConfigList[0].hpfq = ((float32_t)_val / 127.0f) * 2.0f;
        break;

    default:
        break;
    }

    return res;
}

/**
 * @brief Initialize the drum configuration for test mode.
 *
 * @return stm32synth_res_t STM32SYNTH_RES_OK if the initialization was successful, STM32SYNTH_RES_NG otherwise.
 */
stm32synth_res_t stm32synth_drum_init()
{
    drumConfigList[0].waveformType = STM32SYNTH_CHORD_DRUM_TYPE_SIN | STM32SYNTH_CHORD_DRUM_TYPE_SQU | STM32SYNTH_CHORD_DRUM_TYPE_TRI | STM32SYNTH_CHORD_DRUM_TYPE_NOISE;
    return STM32SYNTH_RES_OK;
}
#endif /* STM32SYNTH_DRUM_TESTMODE */

#ifdef STM32SYNTH_DRUM_TESTMODE
static stm32synth_config_drum_t drumConfigList[STM32SYNTH_DRUMCHORD_NUMBER] = {
    {STM32SYNTH_MIDINN_D3, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN | STM32SYNTH_CHORD_DRUM_TYPE_SQU | STM32SYNTH_CHORD_DRUM_TYPE_TRI | STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 0.717, 0.717, 1, 0, 1.000}, // NoteNum:34 Test
#else
static const stm32synth_config_drum_t drumConfigList[STM32SYNTH_DRUMCHORD_NUMBER] = {
#endif /* STM32SYNTH_DRUM_TESTMODE */
    // NN, PITCHforWave2, LPF_FCNN, HPF_FCNN, TYPE, DISTORTION, LPF_Q, HPF_Q, WN_Amp, freqenv_diff, OUTPUT_GAIN
    // original
    /*
    {STM32SYNTH_MIDINN_D3, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 110, 0.717, 0.717, 1, -11776, 1.000},                 // NoteNum:35 Acoustic Bass Drum
    {STM32SYNTH_MIDINN_D3, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 110, 0.717, 0.717, 1, -11776, 1.000},                 // NoteNum:36 Drum1
    {STM32SYNTH_MIDINN_G4, 0, STM32SYNTH_MIDINN_D7, STM32SYNTH_MIDINN_E7, STM32SYNTH_CHORD_DRUM_TYPE_TRI | STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2, 2, 2, 0, 1.000},                   // NoteNum:37 Side Stick
    {STM32SYNTH_MIDINN_F3, 1024, STM32SYNTH_MIDINN_C9, STM32SYNTH_MIDINN_A7, STM32SYNTH_CHORD_DRUM_TYPE_SQU | STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 64, 2, 2, 0.5, 0, 1.000},               // NoteNum:38 Acoustic Snare
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_C6, STM32SYNTH_MIDINN_B5, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2, 2, 2, 0, 1.000},                                                  // NoteNum:39 Hand Clap
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_DS7, STM32SYNTH_MIDINN_G7, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2, 2, 2, 0, 1.000},                                                 // NoteNum:40 Electric Snare
    {STM32SYNTH_MIDINN_E2, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 90, 2, 2, 1, -4864, 1.000},                           // NoteNum:41 Low Floor Tom
    {STM32SYNTH_MIDINN_GS5, 572, STM32SYNTH_MIDINN_FS9, STM32SYNTH_MIDINN_D9, STM32SYNTH_CHORD_DRUM_TYPE_SQU | STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2, 2, 0.5, 0, 1.000},             // NoteNum:42 Closed Hi-Hat
    {STM32SYNTH_MIDINN_GS2, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 90, 2, 2, 1, -4864, 1.000},                          // NoteNum:43 High Floor Tom
    {STM32SYNTH_MIDINN_GS5, 572, STM32SYNTH_MIDINN_FS9, STM32SYNTH_MIDINN_D9, STM32SYNTH_CHORD_DRUM_TYPE_SQU | STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2, 2, 1, 0, 1.000},               // NoteNum:44 Pedal Hi-Hat
    {STM32SYNTH_MIDINN_FS3, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 90, 2, 2, 1, -4864, 1.000},                          // NoteNum:45 Low Tom
    {STM32SYNTH_MIDINN_GS5, 572, STM32SYNTH_MIDINN_FS9, STM32SYNTH_MIDINN_D9, STM32SYNTH_CHORD_DRUM_TYPE_SQU | STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2, 2, 1.5, 0, 1.000},             // NoteNum:46 Open Hi-Hat
    {STM32SYNTH_MIDINN_A2, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_TRI, 90, 2, 2, 1, -4864, 1.000},                           // NoteNum:47 Low Mid Tom
    {STM32SYNTH_MIDINN_D3, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_TRI, 90, 2, 2, 1, -4864, 1.000},                           // NoteNum:48 Hi Mid Tom
    {STM32SYNTH_MIDINN_C3, 80, STM32SYNTH_MIDINN_E9, STM32SYNTH_MIDINN_AS6, STM32SYNTH_CHORD_DRUM_TYPE_SQU | STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 77, 2, 1.5, 2, 0, 1.000},                // NoteNum:49 Crash Cymbal1
    {STM32SYNTH_MIDINN_AS3, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 90, 2, 2, 1, -4864, 1.000},                          // NoteNum:50 High Tom
    {STM32SYNTH_MIDINN_GS5, 572, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_DS8, STM32SYNTH_CHORD_DRUM_TYPE_SQU | STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2, 2, 0.5, 0, 1.000}, // NoteNum:51 Ride Cymbal1
    {STM32SYNTH_MIDINN_AS4, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_E7, STM32SYNTH_CHORD_DRUM_TYPE_SQU | STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2, 2, 1, 0, 1.000},      // NoteNum:52 Chinese Cymbal
    {STM32SYNTH_MIDINN_AS5, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_G8, STM32SYNTH_CHORD_DRUM_TYPE_SQU | STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2, 2, 1, 0, 1.000},      // NoteNum:53 Ride Bell
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_E9, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2, 2, 1, 0, 1.000},                                      // NoteNum:54 Tambourine
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_G6, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2, 2, 1, 0, 1.000},                                      // NoteNum:55 Splash Cymbal
    {STM32SYNTH_MIDINN_GS3, 1024, STM32SYNTH_MIDINN_CS6, STM32SYNTH_MIDINN_CS6, STM32SYNTH_CHORD_DRUM_TYPE_SQU, 128, 2, 2, 1, 0, 1.000},                                                // NoteNum:56 Cowbell
    {STM32SYNTH_MIDINN_D3, 80, STM32SYNTH_MIDINN_E9, STM32SYNTH_MIDINN_AS6, STM32SYNTH_CHORD_DRUM_TYPE_SQU | STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 77, 2, 1.5, 2, 0, 1.000},                // NoteNum:57 Crash Cymbal2
    {STM32SYNTH_MIDINN_GS3, 1024, STM32SYNTH_MIDINN_CS6, STM32SYNTH_MIDINN_CS6, STM32SYNTH_CHORD_DRUM_TYPE_SQU, 128, 2, 2, 1, 0, 1.000},                                                // NoteNum:58 Vibraslap
    {STM32SYNTH_MIDINN_AS5, 572, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_DS8, STM32SYNTH_CHORD_DRUM_TYPE_SQU | STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2, 2, 0.5, 0, 1.000}, // NoteNum:59 Ride Cymbal2
    {STM32SYNTH_MIDINN_E4, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 128, 0.717, 0.717, 1, 0, 1.000},                      // NoteNum:60 Hi Bongo
    {STM32SYNTH_MIDINN_E3, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 128, 0.717, 0.717, 1, 0, 1.000},                      // NoteNum:61 Low Bongo
    {STM32SYNTH_MIDINN_E4, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 128, 0.717, 0.717, 1, 0, 1.000},                      // NoteNum:62 Mute Hi Conga
    {STM32SYNTH_MIDINN_E5, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 128, 0.717, 0.717, 1, 0, 1.000},                      // NoteNum:63 Open Hi Conga
    {STM32SYNTH_MIDINN_D4, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 128, 0.717, 0.717, 1, 0, 1.000},                      // NoteNum:64 Low Conga
    {STM32SYNTH_MIDINN_DS4, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 128, 0.717, 0.717, 1, 0, 1.000},                     // NoteNum:65 High Timbale
    {STM32SYNTH_MIDINN_C3, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 128, 0.717, 0.717, 1, 0, 1.000},                      // NoteNum:66 Low Timbale
    {STM32SYNTH_MIDINN_CS8, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 128, 0.717, 0.717, 1, 0, 1.000},                     // NoteNum:67 High Agogo
    {STM32SYNTH_MIDINN_B6, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 128, 0.717, 0.717, 1, 0, 1.000},                      // NoteNum:68 Low Agogo
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_AS5, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 0.717, 0.717, 1, 0, 1.000},                             // NoteNum:69 Cabassa
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 0.717, 2, 1, 0, 1.000},                      // NoteNum:70 Maracas
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 0.717, 0.717, 1, 0, 1.000},                  // NoteNum:71 Short Whiatle
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 0.717, 0.717, 1, 0, 1.000},                  // NoteNum:72 Long Whistle
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 0.717, 0.717, 1, 0, 1.000},                  // NoteNum:73 Short Guiro
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 0.717, 0.717, 1, 0, 1.000},                  // NoteNum:74 Long Guiro
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 0.717, 0.717, 1, 0, 1.000},                  // NoteNum:75 Claves
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 0.717, 0.717, 1, 0, 1.000},                  // NoteNum:76 Hi Wood Block
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 0.717, 0.717, 1, 0, 1.000},                  // NoteNum:77 Low Wood Block
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 0.717, 0.717, 1, 0, 1.000},                  // NoteNum:78 Mute Cuica
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 0.717, 0.717, 1, 0, 1.000},                  // NoteNum:79 Open Cuica
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 0.717, 0.717, 1, 0, 1.000},                  // NoteNum:80 Mute Triangle
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 0.717, 0.717, 1, 0, 1.000},                  // NoteNum:81 Open Triangle
    //*/

    {STM32SYNTH_MIDINN_D3, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 110, 0.717, 0.717, 1, -11776, 0.486},                                 // NoteNum:35 Acoustic Bass Drum
    {STM32SYNTH_MIDINN_D3, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 110, 0.717, 0.717, 1, -11776, 0.486},                                 // NoteNum:36 Drum1
    {STM32SYNTH_MIDINN_G4, 0, STM32SYNTH_MIDINN_D7, STM32SYNTH_MIDINN_E7, STM32SYNTH_CHORD_DRUM_TYPE_TRI | STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2, 2, 2, 0, 4.016},                                   // NoteNum:37 Side Stick
    {STM32SYNTH_MIDINN_F3, 1024, STM32SYNTH_MIDINN_C9, STM32SYNTH_MIDINN_A7, STM32SYNTH_CHORD_DRUM_TYPE_SQU | STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 64, 2, 2, 0.5, 0, 0.506},                               // NoteNum:38 Acoustic Snare
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_C6, STM32SYNTH_MIDINN_B5, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2, 2, 2, 0, 5.210},                                                                  // NoteNum:39 Hand Clap
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_DS7, STM32SYNTH_MIDINN_G7, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2, 2, 2, 0, 4.710},                                                                 // NoteNum:40 Electric Snare
    {STM32SYNTH_MIDINN_E2, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 90, 2, 2, 1, -4864, 0.501},                                           // NoteNum:41 Low Floor Tom
    {STM32SYNTH_MIDINN_GS5, 572, STM32SYNTH_MIDINN_FS9, STM32SYNTH_MIDINN_D9, STM32SYNTH_CHORD_DRUM_TYPE_SQU | STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2, 2, 0.5, 0, 1.410},                             // NoteNum:42 Closed Hi-Hat
    {STM32SYNTH_MIDINN_GS2, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 90, 2, 2, 1, -4864, 0.518},                                          // NoteNum:43 High Floor Tom
    {STM32SYNTH_MIDINN_GS5, 572, STM32SYNTH_MIDINN_FS9, STM32SYNTH_MIDINN_D9, STM32SYNTH_CHORD_DRUM_TYPE_SQU | STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2, 2, 1, 0, 1.354},                               // NoteNum:44 Pedal Hi-Hat
    {STM32SYNTH_MIDINN_FS3, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 90, 2, 2, 1, -4864, 0.452},                                          // NoteNum:45 Low Tom
    {STM32SYNTH_MIDINN_GS5, 572, STM32SYNTH_MIDINN_FS9, STM32SYNTH_MIDINN_D9, STM32SYNTH_CHORD_DRUM_TYPE_SQU | STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2, 2, 1.5, 0, 1.260},                             // NoteNum:46 Open Hi-Hat
    {STM32SYNTH_MIDINN_A2, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_TRI, 90, 2, 2, 1, -4864, 1.035},                                           // NoteNum:47 Low Mid Tom
    {STM32SYNTH_MIDINN_D3, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_TRI, 90, 2, 2, 1, -4864, 1.024},                                           // NoteNum:48 Hi Mid Tom
    {STM32SYNTH_MIDINN_C3, 80, STM32SYNTH_MIDINN_E9, STM32SYNTH_MIDINN_AS6, STM32SYNTH_CHORD_DRUM_TYPE_SQU | STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 77, 2, 1.5, 2, 0, 0.299},                                // NoteNum:49 Crash Cymbal1
    {STM32SYNTH_MIDINN_AS3, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 90, 2, 2, 1, -4864, 0.482},                                          // NoteNum:50 High Tom
    {STM32SYNTH_MIDINN_GS5, 572, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_DS8, STM32SYNTH_CHORD_DRUM_TYPE_SQU | STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2, 2, 0.5, 0, 1.373},                 // NoteNum:51 Ride Cymbal1
    {STM32SYNTH_MIDINN_AS4, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_E7, STM32SYNTH_CHORD_DRUM_TYPE_SQU | STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2, 2, 1, 0, 1.246},                      // NoteNum:52 Chinese Cymbal
    {STM32SYNTH_MIDINN_AS5, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_G8, STM32SYNTH_CHORD_DRUM_TYPE_SQU | STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2, 2, 1, 0, 1.366},                      // NoteNum:53 Ride Bell
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_E9, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2, 2, 1, 0, 7.215},                                                      // NoteNum:54 Tambourine
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_G6, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2, 2, 1, 0, 6.045},                                                      // NoteNum:55 Splash Cymbal
    {STM32SYNTH_MIDINN_B4, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 128, 2.000, 2.000, 1.000, 0, 0.746},                                  // NoteNum:56 Cowbell
    {STM32SYNTH_MIDINN_D3, 80, STM32SYNTH_MIDINN_E9, STM32SYNTH_MIDINN_AS6, STM32SYNTH_CHORD_DRUM_TYPE_SQU | STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 77, 2, 1.5, 2, 0, 0.381},                                // NoteNum:57 Crash Cymbal2
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2.000, 2.000, 8.293, 0, 0.800},                              // NoteNum:58 Vibraslap
    {STM32SYNTH_MIDINN_AS5, 572, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_DS8, STM32SYNTH_CHORD_DRUM_TYPE_SQU | STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 2, 2, 0.5, 0, 1.397},                 // NoteNum:59 Ride Cymbal2
    {STM32SYNTH_MIDINN_E4, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 128, 0.717, 0.717, 1, 0, 0.604},                                      // NoteNum:60 Hi Bongo
    {STM32SYNTH_MIDINN_E3, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 128, 0.717, 0.717, 1, 0, 0.822},                                      // NoteNum:61 Low Bongo
    {STM32SYNTH_MIDINN_E4, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 128, 0.717, 0.717, 1, 0, 0.605},                                      // NoteNum:62 Mute Hi Conga
    {STM32SYNTH_MIDINN_E5, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 128, 0.717, 0.717, 1, 0, 0.774},                                      // NoteNum:63 Open Hi Conga
    {STM32SYNTH_MIDINN_D4, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 128, 0.717, 0.717, 1, 0, 0.613},                                      // NoteNum:64 Low Conga
    {STM32SYNTH_MIDINN_DS4, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 128, 0.717, 0.717, 1, 0, 0.431},                                     // NoteNum:65 High Timbale
    {STM32SYNTH_MIDINN_C3, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 128, 0.717, 0.717, 1, 0, 0.827},                                      // NoteNum:66 Low Timbale
    {STM32SYNTH_MIDINN_CS8, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 128, 0.717, 0.717, 1, 0, 0.433},                                     // NoteNum:67 High Agogo
    {STM32SYNTH_MIDINN_B6, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 128, 0.717, 0.717, 1, 0, 0.430},                                      // NoteNum:68 Low Agogo
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_AS5, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 0.717, 0.717, 1, 0, 6.753},                                             // NoteNum:69 Cabassa
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 128, 0.717, 2, 1, 0, 6.802},                                      // NoteNum:70 Maracas
    {STM32SYNTH_MIDINN_DS7, -512, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SQU, 128, 0.630, 0.693, 1.000, 0, 0.589},                              // NoteNum:71 Short Whistle
    {STM32SYNTH_MIDINN_D7, -512, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SQU, 128, 0.551, 0.630, 1.000, 0, 0.538},                               // NoteNum:72 Long Whistle
    {STM32SYNTH_MIDINN_EM1, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 120, 0.551, 0.504, 1, 0, 6.594},                                   // NoteNum:73 Short Guiro
    {STM32SYNTH_MIDINN_NONE, 0, STM32SYNTH_MIDINN_E9, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 124, 0.882, 0.614, 1, 0, 7.235},                                              // NoteNum:74 Long Guiro
    {STM32SYNTH_MIDINN_CS7, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_TRI, 128, 0.945, 0.551, 1.000, 0, 1.840},                                 // NoteNum:75 Claves
    {STM32SYNTH_MIDINN_CS6, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 128, 0.866, 0.551, 1.000, 0, 0.724},                                 // NoteNum:76 Hi Wood Block
    {STM32SYNTH_MIDINN_A5, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN, 128, 0.835, 0.567, 1.000, 0, 0.793},                                  // NoteNum:77 Low Wood Block
    {STM32SYNTH_MIDINN_GS5, -512, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SQU, 128, 0.693, 0.929, 1.000, 0, 0.654},                              // NoteNum:78 Mute Cuica
    {STM32SYNTH_MIDINN_GS4, 3072, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SQU, 128, 0.551, 0.520, 1.000, 0, 0.712},                              // NoteNum:79 Open Cuica
    {STM32SYNTH_MIDINN_CSM1, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_SIN | STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 125, 0.740, 0.961, 1, 0, 1.430}, // NoteNum:80 Mute Triangle
    {STM32SYNTH_MIDINN_FM1, 0, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_MIDINN_FILTER_DISABLE, STM32SYNTH_CHORD_DRUM_TYPE_NOISE, 127, 0.898, 0.583, 1, 0, 6.632},                                   // NoteNum:81 Open Triangle
};

#ifndef STM32SYNTH_SIN_CORDIC
static const q15_t sine_lut[1024] = {
    0x0000, 0x00C9, 0x0192, 0x025B, 0x0324, 0x03ED, 0x04B6, 0x057F,
    0x0648, 0x0711, 0x07D9, 0x08A2, 0x096A, 0x0A33, 0x0AFB, 0x0BC4,
    0x0C8C, 0x0D54, 0x0E1C, 0x0EE3, 0x0FAB, 0x1072, 0x113A, 0x1201,
    0x12C8, 0x138F, 0x1455, 0x151C, 0x15E2, 0x16A8, 0x176E, 0x1833,
    0x18F9, 0x19BE, 0x1A82, 0x1B47, 0x1C0B, 0x1CCF, 0x1D93, 0x1E57,
    0x1F1A, 0x1FDD, 0x209F, 0x2161, 0x2223, 0x22E5, 0x23A6, 0x2467,
    0x2528, 0x25E8, 0x26A8, 0x2767, 0x2826, 0x28E5, 0x29A3, 0x2A61,
    0x2B1F, 0x2BDC, 0x2C99, 0x2D55, 0x2E11, 0x2ECC, 0x2F87, 0x3041,
    0x30FB, 0x31B5, 0x326E, 0x3326, 0x33DF, 0x3496, 0x354D, 0x3604,
    0x36BA, 0x376F, 0x3824, 0x38D9, 0x398C, 0x3A40, 0x3AF2, 0x3BA5,
    0x3C56, 0x3D07, 0x3DB8, 0x3E68, 0x3F17, 0x3FC5, 0x4073, 0x4121,
    0x41CE, 0x427A, 0x4325, 0x43D0, 0x447A, 0x4524, 0x45CD, 0x4675,
    0x471C, 0x47C3, 0x4869, 0x490F, 0x49B4, 0x4A58, 0x4AFB, 0x4B9D,
    0x4C3F, 0x4CE0, 0x4D81, 0x4E20, 0x4EBF, 0x4F5D, 0x4FFB, 0x5097,
    0x5133, 0x51CE, 0x5268, 0x5302, 0x539B, 0x5432, 0x54C9, 0x5560,
    0x55F5, 0x568A, 0x571D, 0x57B0, 0x5842, 0x58D3, 0x5964, 0x59F3,
    0x5A82, 0x5B0F, 0x5B9C, 0x5C28, 0x5CB3, 0x5D3E, 0x5DC7, 0x5E4F,
    0x5ED7, 0x5F5D, 0x5FE3, 0x6068, 0x60EB, 0x616E, 0x61F0, 0x6271,
    0x62F1, 0x6370, 0x63EE, 0x646C, 0x64E8, 0x6563, 0x65DD, 0x6656,
    0x66CF, 0x6746, 0x67BC, 0x6832, 0x68A6, 0x6919, 0x698B, 0x69FD,
    0x6A6D, 0x6ADC, 0x6B4A, 0x6BB7, 0x6C23, 0x6C8E, 0x6CF8, 0x6D61,
    0x6DC9, 0x6E30, 0x6E96, 0x6EFB, 0x6F5E, 0x6FC1, 0x7022, 0x7083,
    0x70E2, 0x7140, 0x719D, 0x71F9, 0x7254, 0x72AE, 0x7307, 0x735E,
    0x73B5, 0x740A, 0x745F, 0x74B2, 0x7504, 0x7555, 0x75A5, 0x75F3,
    0x7641, 0x768D, 0x76D8, 0x7722, 0x776B, 0x77B3, 0x77FA, 0x783F,
    0x7884, 0x78C7, 0x7909, 0x794A, 0x7989, 0x79C8, 0x7A05, 0x7A41,
    0x7A7C, 0x7AB6, 0x7AEE, 0x7B26, 0x7B5C, 0x7B91, 0x7BC5, 0x7BF8,
    0x7C29, 0x7C59, 0x7C88, 0x7CB6, 0x7CE3, 0x7D0E, 0x7D39, 0x7D62,
    0x7D89, 0x7DB0, 0x7DD5, 0x7DFA, 0x7E1D, 0x7E3E, 0x7E5F, 0x7E7E,
    0x7E9C, 0x7EB9, 0x7ED5, 0x7EEF, 0x7F09, 0x7F21, 0x7F37, 0x7F4D,
    0x7F61, 0x7F74, 0x7F86, 0x7F97, 0x7FA6, 0x7FB4, 0x7FC1, 0x7FCD,
    0x7FD8, 0x7FE1, 0x7FE9, 0x7FF0, 0x7FF5, 0x7FF9, 0x7FFD, 0x7FFE,
    0x7FFF, 0x7FFE, 0x7FFD, 0x7FF9, 0x7FF5, 0x7FF0, 0x7FE9, 0x7FE1,
    0x7FD8, 0x7FCD, 0x7FC1, 0x7FB4, 0x7FA6, 0x7F97, 0x7F86, 0x7F74,
    0x7F61, 0x7F4D, 0x7F37, 0x7F21, 0x7F09, 0x7EEF, 0x7ED5, 0x7EB9,
    0x7E9C, 0x7E7E, 0x7E5F, 0x7E3E, 0x7E1D, 0x7DFA, 0x7DD5, 0x7DB0,
    0x7D89, 0x7D62, 0x7D39, 0x7D0E, 0x7CE3, 0x7CB6, 0x7C88, 0x7C59,
    0x7C29, 0x7BF8, 0x7BC5, 0x7B91, 0x7B5C, 0x7B26, 0x7AEE, 0x7AB6,
    0x7A7C, 0x7A41, 0x7A05, 0x79C8, 0x7989, 0x794A, 0x7909, 0x78C7,
    0x7884, 0x783F, 0x77FA, 0x77B3, 0x776B, 0x7722, 0x76D8, 0x768D,
    0x7641, 0x75F3, 0x75A5, 0x7555, 0x7504, 0x74B2, 0x745F, 0x740A,
    0x73B5, 0x735E, 0x7307, 0x72AE, 0x7254, 0x71F9, 0x719D, 0x7140,
    0x70E2, 0x7083, 0x7022, 0x6FC1, 0x6F5E, 0x6EFB, 0x6E96, 0x6E30,
    0x6DC9, 0x6D61, 0x6CF8, 0x6C8E, 0x6C23, 0x6BB7, 0x6B4A, 0x6ADC,
    0x6A6D, 0x69FD, 0x698B, 0x6919, 0x68A6, 0x6832, 0x67BC, 0x6746,
    0x66CF, 0x6656, 0x65DD, 0x6563, 0x64E8, 0x646C, 0x63EE, 0x6370,
    0x62F1, 0x6271, 0x61F0, 0x616E, 0x60EB, 0x6068, 0x5FE3, 0x5F5D,
    0x5ED7, 0x5E4F, 0x5DC7, 0x5D3E, 0x5CB3, 0x5C28, 0x5B9C, 0x5B0F,
    0x5A82, 0x59F3, 0x5964, 0x58D3, 0x5842, 0x57B0, 0x571D, 0x568A,
    0x55F5, 0x5560, 0x54C9, 0x5432, 0x539B, 0x5302, 0x5268, 0x51CE,
    0x5133, 0x5097, 0x4FFB, 0x4F5D, 0x4EBF, 0x4E20, 0x4D81, 0x4CE0,
    0x4C3F, 0x4B9D, 0x4AFB, 0x4A58, 0x49B4, 0x490F, 0x4869, 0x47C3,
    0x471C, 0x4675, 0x45CD, 0x4524, 0x447A, 0x43D0, 0x4325, 0x427A,
    0x41CE, 0x4121, 0x4073, 0x3FC5, 0x3F17, 0x3E68, 0x3DB8, 0x3D07,
    0x3C56, 0x3BA5, 0x3AF2, 0x3A40, 0x398C, 0x38D9, 0x3824, 0x376F,
    0x36BA, 0x3604, 0x354D, 0x3496, 0x33DF, 0x3326, 0x326E, 0x31B5,
    0x30FB, 0x3041, 0x2F87, 0x2ECC, 0x2E11, 0x2D55, 0x2C99, 0x2BDC,
    0x2B1F, 0x2A61, 0x29A3, 0x28E5, 0x2826, 0x2767, 0x26A8, 0x25E8,
    0x2528, 0x2467, 0x23A6, 0x22E5, 0x2223, 0x2161, 0x209F, 0x1FDD,
    0x1F1A, 0x1E57, 0x1D93, 0x1CCF, 0x1C0B, 0x1B47, 0x1A82, 0x19BE,
    0x18F9, 0x1833, 0x176E, 0x16A8, 0x15E2, 0x151C, 0x1455, 0x138F,
    0x12C8, 0x1201, 0x113A, 0x1072, 0x0FAB, 0x0EE3, 0x0E1C, 0x0D54,
    0x0C8C, 0x0BC4, 0x0AFB, 0x0A33, 0x096A, 0x08A2, 0x07D9, 0x0711,
    0x0648, 0x057F, 0x04B6, 0x03ED, 0x0324, 0x025B, 0x0192, 0x00C9,
    0x0000, -0x00C9, -0x0192, -0x025B, -0x0324, -0x03ED, -0x04B6, -0x057F,
    -0x0648, -0x0711, -0x07D9, -0x08A2, -0x096A, -0x0A33, -0x0AFB, -0x0BC4,
    -0x0C8C, -0x0D54, -0x0E1C, -0x0EE3, -0x0FAB, -0x1072, -0x113A, -0x1201,
    -0x12C8, -0x138F, -0x1455, -0x151C, -0x15E2, -0x16A8, -0x176E, -0x1833,
    -0x18F9, -0x19BE, -0x1A82, -0x1B47, -0x1C0B, -0x1CCF, -0x1D93, -0x1E57,
    -0x1F1A, -0x1FDD, -0x209F, -0x2161, -0x2223, -0x22E5, -0x23A6, -0x2467,
    -0x2528, -0x25E8, -0x26A8, -0x2767, -0x2826, -0x28E5, -0x29A3, -0x2A61,
    -0x2B1F, -0x2BDC, -0x2C99, -0x2D55, -0x2E11, -0x2ECC, -0x2F87, -0x3041,
    -0x30FB, -0x31B5, -0x326E, -0x3326, -0x33DF, -0x3496, -0x354D, -0x3604,
    -0x36BA, -0x376F, -0x3824, -0x38D9, -0x398C, -0x3A40, -0x3AF2, -0x3BA5,
    -0x3C56, -0x3D07, -0x3DB8, -0x3E68, -0x3F17, -0x3FC5, -0x4073, -0x4121,
    -0x41CE, -0x427A, -0x4325, -0x43D0, -0x447A, -0x4524, -0x45CD, -0x4675,
    -0x471C, -0x47C3, -0x4869, -0x490F, -0x49B4, -0x4A58, -0x4AFB, -0x4B9D,
    -0x4C3F, -0x4CE0, -0x4D81, -0x4E20, -0x4EBF, -0x4F5D, -0x4FFB, -0x5097,
    -0x5133, -0x51CE, -0x5268, -0x5302, -0x539B, -0x5432, -0x54C9, -0x5560,
    -0x55F5, -0x568A, -0x571D, -0x57B0, -0x5842, -0x58D3, -0x5964, -0x59F3,
    -0x5A82, -0x5B0F, -0x5B9C, -0x5C28, -0x5CB3, -0x5D3E, -0x5DC7, -0x5E4F,
    -0x5ED7, -0x5F5D, -0x5FE3, -0x6068, -0x60EB, -0x616E, -0x61F0, -0x6271,
    -0x62F1, -0x6370, -0x63EE, -0x646C, -0x64E8, -0x6563, -0x65DD, -0x6656,
    -0x66CF, -0x6746, -0x67BC, -0x6832, -0x68A6, -0x6919, -0x698B, -0x69FD,
    -0x6A6D, -0x6ADC, -0x6B4A, -0x6BB7, -0x6C23, -0x6C8E, -0x6CF8, -0x6D61,
    -0x6DC9, -0x6E30, -0x6E96, -0x6EFB, -0x6F5E, -0x6FC1, -0x7022, -0x7083,
    -0x70E2, -0x7140, -0x719D, -0x71F9, -0x7254, -0x72AE, -0x7307, -0x735E,
    -0x73B5, -0x740A, -0x745F, -0x74B2, -0x7504, -0x7555, -0x75A5, -0x75F3,
    -0x7641, -0x768D, -0x76D8, -0x7722, -0x776B, -0x77B3, -0x77FA, -0x783F,
    -0x7884, -0x78C7, -0x7909, -0x794A, -0x7989, -0x79C8, -0x7A05, -0x7A41,
    -0x7A7C, -0x7AB6, -0x7AEE, -0x7B26, -0x7B5C, -0x7B91, -0x7BC5, -0x7BF8,
    -0x7C29, -0x7C59, -0x7C88, -0x7CB6, -0x7CE3, -0x7D0E, -0x7D39, -0x7D62,
    -0x7D89, -0x7DB0, -0x7DD5, -0x7DFA, -0x7E1D, -0x7E3E, -0x7E5F, -0x7E7E,
    -0x7E9C, -0x7EB9, -0x7ED5, -0x7EEF, -0x7F09, -0x7F21, -0x7F37, -0x7F4D,
    -0x7F61, -0x7F74, -0x7F86, -0x7F97, -0x7FA6, -0x7FB4, -0x7FC1, -0x7FCD,
    -0x7FD8, -0x7FE1, -0x7FE9, -0x7FF0, -0x7FF5, -0x7FF9, -0x7FFD, -0x7FFE,
    -0x7FFF, -0x7FFE, -0x7FFD, -0x7FF9, -0x7FF5, -0x7FF0, -0x7FE9, -0x7FE1,
    -0x7FD8, -0x7FCD, -0x7FC1, -0x7FB4, -0x7FA6, -0x7F97, -0x7F86, -0x7F74,
    -0x7F61, -0x7F4D, -0x7F37, -0x7F21, -0x7F09, -0x7EEF, -0x7ED5, -0x7EB9,
    -0x7E9C, -0x7E7E, -0x7E5F, -0x7E3E, -0x7E1D, -0x7DFA, -0x7DD5, -0x7DB0,
    -0x7D89, -0x7D62, -0x7D39, -0x7D0E, -0x7CE3, -0x7CB6, -0x7C88, -0x7C59,
    -0x7C29, -0x7BF8, -0x7BC5, -0x7B91, -0x7B5C, -0x7B26, -0x7AEE, -0x7AB6,
    -0x7A7C, -0x7A41, -0x7A05, -0x79C8, -0x7989, -0x794A, -0x7909, -0x78C7,
    -0x7884, -0x783F, -0x77FA, -0x77B3, -0x776B, -0x7722, -0x76D8, -0x768D,
    -0x7641, -0x75F3, -0x75A5, -0x7555, -0x7504, -0x74B2, -0x745F, -0x740A,
    -0x73B5, -0x735E, -0x7307, -0x72AE, -0x7254, -0x71F9, -0x719D, -0x7140,
    -0x70E2, -0x7083, -0x7022, -0x6FC1, -0x6F5E, -0x6EFB, -0x6E96, -0x6E30,
    -0x6DC9, -0x6D61, -0x6CF8, -0x6C8E, -0x6C23, -0x6BB7, -0x6B4A, -0x6ADC,
    -0x6A6D, -0x69FD, -0x698B, -0x6919, -0x68A6, -0x6832, -0x67BC, -0x6746,
    -0x66CF, -0x6656, -0x65DD, -0x6563, -0x64E8, -0x646C, -0x63EE, -0x6370,
    -0x62F1, -0x6271, -0x61F0, -0x616E, -0x60EB, -0x6068, -0x5FE3, -0x5F5D,
    -0x5ED7, -0x5E4F, -0x5DC7, -0x5D3E, -0x5CB3, -0x5C28, -0x5B9C, -0x5B0F,
    -0x5A82, -0x59F3, -0x5964, -0x58D3, -0x5842, -0x57B0, -0x571D, -0x568A,
    -0x55F5, -0x5560, -0x54C9, -0x5432, -0x539B, -0x5302, -0x5268, -0x51CE,
    -0x5133, -0x5097, -0x4FFB, -0x4F5D, -0x4EBF, -0x4E20, -0x4D81, -0x4CE0,
    -0x4C3F, -0x4B9D, -0x4AFB, -0x4A58, -0x49B4, -0x490F, -0x4869, -0x47C3,
    -0x471C, -0x4675, -0x45CD, -0x4524, -0x447A, -0x43D0, -0x4325, -0x427A,
    -0x41CE, -0x4121, -0x4073, -0x3FC5, -0x3F17, -0x3E68, -0x3DB8, -0x3D07,
    -0x3C56, -0x3BA5, -0x3AF2, -0x3A40, -0x398C, -0x38D9, -0x3824, -0x376F,
    -0x36BA, -0x3604, -0x354D, -0x3496, -0x33DF, -0x3326, -0x326E, -0x31B5,
    -0x30FB, -0x3041, -0x2F87, -0x2ECC, -0x2E11, -0x2D55, -0x2C99, -0x2BDC,
    -0x2B1F, -0x2A61, -0x29A3, -0x28E5, -0x2826, -0x2767, -0x26A8, -0x25E8,
    -0x2528, -0x2467, -0x23A6, -0x22E5, -0x2223, -0x2161, -0x209F, -0x1FDD,
    -0x1F1A, -0x1E57, -0x1D93, -0x1CCF, -0x1C0B, -0x1B47, -0x1A82, -0x19BE,
    -0x18F9, -0x1833, -0x176E, -0x16A8, -0x15E2, -0x151C, -0x1455, -0x138F,
    -0x12C8, -0x1201, -0x113A, -0x1072, -0x0FAB, -0x0EE3, -0x0E1C, -0x0D54,
    -0x0C8C, -0x0BC4, -0x0AFB, -0x0A33, -0x096A, -0x08A2, -0x07D9, -0x0711,
    -0x0648, -0x057F, -0x04B6, -0x03ED, -0x0324, -0x025B, -0x0192, -0x00C9};
#endif /* STM32SYNTH_SIN_CORDIC */

static const float32_t exp_neg2_table[257] = {
    1.00000000, 0.99221794, 0.98449644, 0.97683502, 0.96923323, 0.96169060, 0.95420667, 0.94678097,
    0.93941306, 0.93210249, 0.92484881, 0.91765158, 0.91051036, 0.90342471, 0.89639421, 0.88941841,
    0.88249690, 0.87562926, 0.86881506, 0.86205388, 0.85534533, 0.84868898, 0.84208443, 0.83553127,
    0.82902912, 0.82257756, 0.81617621, 0.80982468, 0.80352257, 0.79726951, 0.79106511, 0.78490899,
    0.77880078, 0.77274011, 0.76672660, 0.76075988, 0.75483960, 0.74896539, 0.74313690, 0.73735376,
    0.73161563, 0.72592215, 0.72027298, 0.71466777, 0.70910618, 0.70358787, 0.69811251, 0.69267976,
    0.68728928, 0.68194075, 0.67663385, 0.67136824, 0.66614361, 0.66095964, 0.65581601, 0.65071241,
    0.64564853, 0.64062405, 0.63563867, 0.63069209, 0.62578401, 0.62091412, 0.61608213, 0.61128774,
    0.60653066, 0.60181060, 0.59712727, 0.59248039, 0.58786967, 0.58329484, 0.57875560, 0.57425169,
    0.56978282, 0.56534874, 0.56094916, 0.55658382, 0.55225245, 0.54795479, 0.54369057, 0.53945954,
    0.53526143, 0.53109599, 0.52696297, 0.52286211, 0.51879317, 0.51475589, 0.51075002, 0.50677533,
    0.50283158, 0.49891851, 0.49503590, 0.49118350, 0.48736108, 0.48356840, 0.47980524, 0.47607137,
    0.47236655, 0.46869057, 0.46504319, 0.46142419, 0.45783336, 0.45427047, 0.45073531, 0.44722766,
    0.44374731, 0.44029404, 0.43686765, 0.43346791, 0.43009464, 0.42674762, 0.42342664, 0.42013151,
    0.41686202, 0.41361797, 0.41039917, 0.40720542, 0.40403652, 0.40089229, 0.39777252, 0.39467703,
    0.39160563, 0.38855813, 0.38553434, 0.38253409, 0.37955719, 0.37660345, 0.37367270, 0.37076476,
    0.36787944, 0.36501658, 0.36217600, 0.35935752, 0.35656098, 0.35378620, 0.35103302, 0.34830125,
    0.34559075, 0.34290134, 0.34023286, 0.33758515, 0.33495804, 0.33235138, 0.32976500, 0.32719875,
    0.32465247, 0.32212600, 0.31961920, 0.31713190, 0.31466396, 0.31221523, 0.30978555, 0.30737478,
    0.30498277, 0.30260937, 0.30025445, 0.29791785, 0.29559944, 0.29329906, 0.29101659, 0.28875188,
    0.28650480, 0.28427520, 0.28206295, 0.27986792, 0.27768997, 0.27552897, 0.27338479, 0.27125729,
    0.26914635, 0.26705184, 0.26497362, 0.26291158, 0.26086559, 0.25883551, 0.25682124, 0.25482264,
    0.25283960, 0.25087198, 0.24891968, 0.24698257, 0.24506054, 0.24315346, 0.24126123, 0.23938372,
    0.23752082, 0.23567242, 0.23383840, 0.23201866, 0.23021307, 0.22842154, 0.22664395, 0.22488019,
    0.22313016, 0.22139375, 0.21967085, 0.21796136, 0.21626517, 0.21458218, 0.21291229, 0.21125539,
    0.20961139, 0.20798018, 0.20636166, 0.20475574, 0.20316232, 0.20158130, 0.20001258, 0.19845607,
    0.19691168, 0.19537930, 0.19385884, 0.19235022, 0.19085334, 0.18936811, 0.18789443, 0.18643223,
    0.18498140, 0.18354186, 0.18211353, 0.18069631, 0.17929012, 0.17789487, 0.17651048, 0.17513687,
    0.17377394, 0.17242162, 0.17107983, 0.16974847, 0.16842748, 0.16711677, 0.16581626, 0.16452586,
    0.16324551, 0.16197513, 0.16071463, 0.15946393, 0.15822298, 0.15699168, 0.15576996, 0.15455774,
    0.15335497, 0.15216155, 0.15097742, 0.14980250, 0.14863673, 0.14748003, 0.14633233, 0.14519356,
    0.14406366, 0.14294255, 0.14183016, 0.14072643, 0.13963129, 0.13854467, 0.13746650, 0.13639673,
    0.13533528};
