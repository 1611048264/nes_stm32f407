/**
 * @file    nes_apu.c
 * @brief   Portable NES Emulator - 5-Channel Fixed-Point Audio Synthesis Engine
 * @note    Fixed elapsed_cycles / clocks desynchronization bug that collapsed sub-frame APU timestamps.
 */

#include <string.h>
#include "nes_apu.h"

#if NES_ENABLE_SOUND

#define APU_OVERSAMPLE
#define APU_VOLUME_DECAY(x)     ((x) -= ((x) >> 7))

static const uint8_t vbl_length[32] =
{
    5, 127, 10, 1, 19, 2, 40, 3, 80, 4, 30, 5, 7, 6, 13, 7,
    6, 8, 12, 9, 24, 10, 48, 11, 96, 12, 36, 13, 8, 14, 16, 15
};

static const int freq_limit[8] =
{
    0x3FF, 0x555, 0x666, 0x71C, 0x787, 0x7C1, 0x7E0, 0x7F0
};

static const int noise_freq[16] =
{
    4, 8, 16, 32, 64, 96, 128, 160,
    202, 254, 380, 508, 762, 1016, 2034, 4068
};

static const int dmc_clocks[16] =
{
    428, 380, 340, 320, 286, 254, 226, 214,
    190, 160, 142, 128, 106, 85, 72, 54
};

static const int duty_lut[4] = { 2, 4, 8, 12 };

#define APU_QEMPTY()            (apu->q_head == apu->q_tail)

static void apu_enqueue(const apudata_t *d)
{
    apu->queue[apu->q_head] = *d;
    apu->q_head = (apu->q_head + 1) & APUQUEUE_MASK;
}

static apudata_t *apu_dequeue(void)
{
    int loc = apu->q_tail;
    apu->q_tail = (apu->q_tail + 1) & APUQUEUE_MASK;
    return &apu->queue[loc];
}

static void apu_setchan(int chan, uint8_t enabled)
{
    apu->mix_enable[chan] = enabled;
}

static char shift_register15(uint8_t xor_tap)
{
    static int sreg = 0x4000;
    int bit0, tap, bit14;

    bit0  = sreg & 1;
    tap   = (sreg & xor_tap) ? 1 : 0;
    bit14 = (bit0 ^ tap);
    sreg >>= 1;
    sreg |= (bit14 << 14);
    return (char)(bit0 ^ 1);
}

#define APU_RECTANGLE_OUTPUT    (chan->output_vol)
static int apu_rectangle(rectangle_t *chan)
{
    int output;
    int num_times;
    int total;

    APU_VOLUME_DECAY(chan->output_vol);

    if (FALSE == chan->enabled || 0 == chan->vbl_length)
        return APU_RECTANGLE_OUTPUT;

    if (FALSE == chan->holdnote)
        chan->vbl_length--;

    {
        int env_phase = chan->env_phase - 4;
        int env_delay = chan->env_delay;
        int holdnote  = chan->holdnote;
        int env_vol   = chan->env_vol;

        while (env_phase < 0)
        {
            if (env_delay == 0) break;
            env_phase += env_delay;

            if (holdnote)
                env_vol = (env_vol + 1) & 0x0F;
            else if (env_vol < 0x0F)
                env_vol++;
        }

        chan->env_phase = env_phase;
        chan->env_vol   = (uint8_t)env_vol;
    }

    if (chan->freq < 8 || (FALSE == chan->sweep_inc && chan->freq > chan->freq_limit))
        return APU_RECTANGLE_OUTPUT;

    if (chan->sweep_on && chan->sweep_shifts)
    {
        chan->sweep_phase -= 2;

        while (chan->sweep_phase < 0)
        {
            if (chan->sweep_delay == 0) break;
            chan->sweep_phase += chan->sweep_delay;

            if (chan->sweep_inc)
            {
                if (TRUE == chan->sweep_complement)
                    chan->freq += ~(chan->freq >> chan->sweep_shifts);
                else
                    chan->freq -= (chan->freq >> chan->sweep_shifts);
            }
            else
            {
                chan->freq += (chan->freq >> chan->sweep_shifts);
            }
        }
    }

    chan->phaseacc -= apu->cycle_rate;
    if (chan->phaseacc >= 0)
        return APU_RECTANGLE_OUTPUT;

    num_times = total = 0;
    if (chan->fixed_envelope)
        output = chan->volume << 8;
    else
        output = (chan->env_vol ^ 0x0F) << 8;

    while (chan->phaseacc < 0)
    {
        chan->phaseacc += APU_TO_FIXED(chan->freq + 1);
        chan->adder = (chan->adder + 1) & 0x0F;

        if (chan->adder < chan->duty_flip)
            total += output;
        else
            total -= output;

        num_times++;
    }

    if (num_times > 0)
        chan->output_vol = total / num_times;

    return APU_RECTANGLE_OUTPUT;
}

#define APU_TRIANGLE_OUTPUT     (chan->output_vol + (chan->output_vol >> 2))
static int apu_triangle(triangle_t *chan)
{
    APU_VOLUME_DECAY(chan->output_vol);

    if (FALSE == chan->enabled || 0 == chan->vbl_length)
        return APU_TRIANGLE_OUTPUT;

    if (chan->counter_started)
    {
        if (chan->linear_length > 0)
            chan->linear_length--;

        if (chan->vbl_length && FALSE == chan->holdnote)
            chan->vbl_length--;
    }
    else if (FALSE == chan->holdnote && chan->write_latency)
    {
        if (--chan->write_latency == 0)
            chan->counter_started = TRUE;
    }

    if (0 == chan->linear_length || chan->freq < APU_TO_FIXED(4))
        return APU_TRIANGLE_OUTPUT;

    chan->phaseacc -= apu->cycle_rate;

    while (chan->phaseacc < 0)
    {
        chan->phaseacc += chan->freq;
        chan->adder = (chan->adder + 1) & 0x1F;

        if (chan->adder & 0x10)
            chan->output_vol -= (2 << 8);
        else
            chan->output_vol += (2 << 8);
    }

    return APU_TRIANGLE_OUTPUT;
}

#define APU_NOISE_OUTPUT        ((chan->output_vol + chan->output_vol + chan->output_vol) >> 2)
static int apu_noise(noise_t *chan)
{
    int outvol;
    int num_times;
    int total;

    APU_VOLUME_DECAY(chan->output_vol);

    if (FALSE == chan->enabled || 0 == chan->vbl_length)
        return APU_NOISE_OUTPUT;

    if (FALSE == chan->holdnote)
        chan->vbl_length--;

    {
        int env_phase = chan->env_phase - 4;
        int env_delay = chan->env_delay;
        int holdnote  = chan->holdnote;
        int env_vol   = chan->env_vol;

        while (env_phase < 0)
        {
            if (env_delay == 0) break;
            env_phase += env_delay;

            if (holdnote)
                env_vol = (env_vol + 1) & 0x0F;
            else if (env_vol < 0x0F)
                env_vol++;
        }

        chan->env_phase = env_phase;
        chan->env_vol   = (uint8_t)env_vol;
    }

    chan->phaseacc -= apu->cycle_rate;
    if (chan->phaseacc >= 0)
        return APU_NOISE_OUTPUT;

    num_times = total = 0;
    if (chan->fixed_envelope)
        outvol = chan->volume << 8;
    else
        outvol = (chan->env_vol ^ 0x0F) << 8;

    while (chan->phaseacc < 0)
    {
        if (chan->freq == 0) break;
        chan->phaseacc += chan->freq;

        if (shift_register15(chan->xor_tap))
            total += outvol;
        else
            total -= outvol;

        num_times++;
    }

    if (num_times > 0)
        chan->output_vol = total / num_times;

    return APU_NOISE_OUTPUT;
}

static void apu_dmcreload(dmc_t *chan)
{
    chan->address     = chan->cached_addr;
    chan->dma_length  = chan->cached_dmalength;
    chan->irq_occurred = FALSE;
}

#define APU_DMC_OUTPUT          ((chan->output_vol + chan->output_vol + chan->output_vol) >> 2)
static int apu_dmc(dmc_t *chan)
{
    int delta_bit;

    APU_VOLUME_DECAY(chan->output_vol);

    if (chan->dma_length)
    {
        chan->phaseacc -= apu->cycle_rate;

        while (chan->phaseacc < 0)
        {
            if (chan->freq == 0) break;
            chan->phaseacc += chan->freq;

            delta_bit = (chan->dma_length & 7) ^ 7;

            if (7 == delta_bit)
            {
                chan->cur_byte = K6502_Read((uint16_t)chan->address);
                clocks++;

                if (0xFFFFU == chan->address)
                    chan->address = 0x8000U;
                else
                    chan->address++;
            }

            if (--chan->dma_length == 0)
            {
                if (chan->looping)
                {
                    apu_dmcreload(chan);
                }
                else
                {
                    if (chan->irq_gen)
                        chan->irq_occurred = TRUE;

                    chan->enabled = FALSE;
                    break;
                }
            }

            if (chan->cur_byte & (1 << delta_bit))
            {
                if (chan->regs[1] < 0x7DU)
                {
                    chan->regs[1] += 2U;
                    chan->output_vol += (2 << 8);
                }
            }
            else
            {
                if (chan->regs[1] > 1U)
                {
                    chan->regs[1] -= 2U;
                    chan->output_vol -= (2 << 8);
                }
            }
        }
    }

    return APU_DMC_OUTPUT;
}

static void apu_regwrite(uint32_t address, uint8_t value)
{
    int chan = (address & 4U) ? 1 : 0;
    rectangle_t *rect = chan ? &(apu->rectangle[1]) : &(apu->rectangle[0]);

    switch (address)
    {
        case APU_WRA0:
        case APU_WRB0:
            rect->regs[0]        = value;
            rect->volume         = value & 0x0FU;
            rect->env_delay      = apu->decay_lut[value & 0x0FU];
            rect->holdnote       = (value & 0x20U) ? TRUE : FALSE;
            rect->fixed_envelope = (value & 0x10U) ? TRUE : FALSE;
            rect->duty_flip      = duty_lut[value >> 6];
            break;

        case APU_WRA1:
        case APU_WRB1:
            rect->regs[1]      = value;
            rect->sweep_on     = (value & 0x80U) ? TRUE : FALSE;
            rect->sweep_shifts = value & 7U;
            rect->sweep_delay  = apu->decay_lut[(value >> 4) & 7U];
            rect->sweep_inc    = (value & 0x08U) ? TRUE : FALSE;
            rect->freq_limit   = freq_limit[value & 7U];
            break;

        case APU_WRA2:
        case APU_WRB2:
            rect->regs[2] = value;
            rect->freq    = (rect->freq & ~0xFF) | value;
            break;

        case APU_WRA3:
        case APU_WRB3:
            rect->regs[3]    = value;
            rect->vbl_length = apu->vbl_lut[value >> 3];
            rect->env_vol    = 0;
            rect->freq       = (((int)(value & 7U)) << 8) | (rect->freq & 0xFF);
            rect->adder      = 0;
            break;

        case APU_WRC0:
        {
            triangle_t *tri = &(apu->triangle);
            tri->regs[0]  = value;
            tri->holdnote = (value & 0x80U) ? TRUE : FALSE;
            if (FALSE == tri->counter_started && tri->vbl_length)
                tri->linear_length = apu->trilength_lut[value & 0x7FU];
            break;
        }

        case APU_WRC2:
        {
            triangle_t *tri = &(apu->triangle);
            tri->regs[1] = value;
            tri->freq    = APU_TO_FIXED(((((int)(tri->regs[2] & 7U)) << 8) + value) + 1);
            break;
        }

        case APU_WRC3:
        {
            triangle_t *tri = &(apu->triangle);
            int cyc_per_sample = APU_FROM_FIXED(apu->cycle_rate);
            tri->regs[2]         = value;
            tri->write_latency   = (cyc_per_sample > 0) ? (228 / cyc_per_sample) : 3;
            tri->freq            = APU_TO_FIXED(((((int)(value & 7U)) << 8) + tri->regs[1]) + 1);
            tri->vbl_length      = apu->vbl_lut[value >> 3];
            tri->counter_started = FALSE;
            tri->linear_length   = apu->trilength_lut[tri->regs[0] & 0x7FU];
            break;
        }

        case APU_WRD0:
        {
            noise_t *noise = &(apu->noise);
            noise->regs[0]        = value;
            noise->env_delay      = apu->decay_lut[value & 0x0FU];
            noise->holdnote       = (value & 0x20U) ? TRUE : FALSE;
            noise->fixed_envelope = (value & 0x10U) ? TRUE : FALSE;
            noise->volume         = value & 0x0FU;
            break;
        }

        case APU_WRD2:
        {
            noise_t *noise = &(apu->noise);
            noise->regs[1] = value;
            noise->freq    = APU_TO_FIXED(noise_freq[value & 0x0FU]);
            noise->xor_tap = (value & 0x80U) ? 0x40U : 0x02U;
            break;
        }

        case APU_WRD3:
        {
            noise_t *noise = &(apu->noise);
            noise->regs[2]    = value;
            noise->vbl_length = apu->vbl_lut[value >> 3];
            noise->env_vol    = 0;
            break;
        }

        case APU_WRE0:
        {
            dmc_t *dmc = &(apu->dmc);
            dmc->regs[0] = value;
            dmc->freq    = APU_TO_FIXED(dmc_clocks[value & 0x0FU]);
            dmc->looping = (value & 0x40U) ? TRUE : FALSE;
            if (value & 0x80U)
            {
                dmc->irq_gen = TRUE;
            }
            else
            {
                dmc->irq_gen      = FALSE;
                dmc->irq_occurred = FALSE;
            }
            break;
        }

        case APU_WRE1:
        {
            dmc_t *dmc = &(apu->dmc);
            value &= 0x7FU;
            dmc->output_vol += (((int)value - (int)dmc->regs[1]) << 8);
            dmc->regs[1]     = value;
            break;
        }

        case APU_WRE2:
        {
            dmc_t *dmc = &(apu->dmc);
            dmc->regs[2]     = value;
            dmc->cached_addr = 0xC000U + ((uint32_t)value << 6);
            break;
        }

        case APU_WRE3:
        {
            dmc_t *dmc = &(apu->dmc);
            dmc->regs[3]          = value;
            dmc->cached_dmalength = (((int)value << 4) + 1) << 3;
            break;
        }

        case APU_SMASK:
        {
            dmc_t      *dmc   = &(apu->dmc);
            triangle_t *tri   = &(apu->triangle);
            noise_t    *noise = &(apu->noise);

            dmc->enabled    = (value & 0x10U) ? TRUE : FALSE;
            apu->enable_reg = value;

            for (chan = 0; chan < 2; chan++)
            {
                if (value & (1U << chan))
                {
                    apu->rectangle[chan].enabled = TRUE;
                }
                else
                {
                    apu->rectangle[chan].enabled    = FALSE;
                    apu->rectangle[chan].vbl_length = 0;
                }
            }

            if (value & 0x04U)
            {
                tri->enabled = TRUE;
            }
            else
            {
                tri->enabled         = FALSE;
                tri->vbl_length      = 0;
                tri->linear_length   = 0;
                tri->counter_started = FALSE;
                tri->write_latency   = 0;
            }

            if (value & 0x08U)
            {
                noise->enabled = TRUE;
            }
            else
            {
                noise->enabled    = FALSE;
                noise->vbl_length = 0;
            }

            if (value & 0x10U)
            {
                if (0 == dmc->dma_length)
                    apu_dmcreload(dmc);
            }
            else
            {
                dmc->dma_length = 0;
            }

            dmc->irq_occurred = FALSE;
            break;
        }

        case 0x4009U:
        case 0x400DU:
            break;

        default:
            if (apu->ext)
            {
                apu_memwrite *mw = apu->ext->mem_write;
                while (mw->max_range != -1)
                {
                    if ((mw->min_range <= (int32_t)address) && (mw->max_range >= (int32_t)address))
                    {
                        mw->write_func(address, value);
                        break;
                    }
                    mw++;
                }
            }
            break;
    }
}

uint8_t Apu_Read4015(uint32_t address)
{
    uint8_t value = 0;
    (void)address;

    if (apu->rectangle[0].enabled && apu->rectangle[0].vbl_length) value |= 0x01U;
    if (apu->rectangle[1].enabled && apu->rectangle[1].vbl_length) value |= 0x02U;
    if (apu->triangle.enabled     && apu->triangle.vbl_length)     value |= 0x04U;
    if (apu->noise.enabled        && apu->noise.vbl_length)        value |= 0x08U;
    if (apu->dmc.enabled)                                          value |= 0x10U;
    if (apu->dmc.irq_occurred)                                     value |= 0x80U;

    return value;
}

void Apu_Write4017(uint8_t value, uint32_t address)
{
    (void)value;
    (void)address;
}

void Apu_Write4015(uint8_t value, uint32_t address)
{
    apudata_t d;
    apu->dmc.enabled = (value & 0x10U) ? TRUE : FALSE;
    d.timestamp      = clocks;
    d.address        = address | 0x4000U;
    d.value          = value;
    apu_enqueue(&d);
}

void Apu_Write(uint8_t value, uint32_t address)
{
    apudata_t d;
    d.timestamp = clocks;
    d.address   = address | 0x4000U;
    d.value     = value;
    apu_enqueue(&d);
}

void apu_process(int16_t *buffer, int num_samples)
{
    apudata_t *d;
    uint32_t elapsed_cycles;
    static int prev_sample = 0;
    int next_sample, accum;

    elapsed_cycles = apu->elapsed_cycles;

    if (NULL == buffer)
    {
        while (num_samples--)
        {
            while ((FALSE == APU_QEMPTY()) && (apu->queue[apu->q_tail].timestamp <= elapsed_cycles))
            {
                d = apu_dequeue();
                apu_regwrite(d->address, d->value);
            }
            elapsed_cycles += (uint32_t)APU_FROM_FIXED(apu->cycle_rate);
        }
    }
    else
    {
        uint8_t *mix_enable = apu->mix_enable;
        apu->buffer = buffer;

        while (num_samples--)
        {
            while ((FALSE == APU_QEMPTY()) && (apu->queue[apu->q_tail].timestamp <= elapsed_cycles))
            {
                d = apu_dequeue();
                apu_regwrite(d->address, d->value);
            }

            elapsed_cycles += (uint32_t)APU_FROM_FIXED(apu->cycle_rate);

            accum = 0;
            if (mix_enable[0]) accum += apu_rectangle(&apu->rectangle[0]);
            if (mix_enable[1]) accum += apu_rectangle(&apu->rectangle[1]);
            if (mix_enable[2]) accum += apu_triangle(&apu->triangle);
            if (mix_enable[3]) accum += apu_noise(&apu->noise);
            if (mix_enable[4]) accum += apu_dmc(&apu->dmc);
            if (apu->ext && mix_enable[5]) accum += apu->ext->process();

            if (APU_FILTER_NONE != apu->filter_type)
            {
                next_sample = accum;
                if (APU_FILTER_LOWPASS == apu->filter_type)
                {
                    accum = (accum + prev_sample) >> 1;
                }
                else
                {
                    accum = (accum + accum + accum + prev_sample) >> 2;
                }
                prev_sample = next_sample;
            }

            accum <<= 1;
            if (accum > 0x7FFF)       accum = 0x7FFF;
            else if (accum < -0x8000) accum = -0x8000;

            *buffer++ = (int16_t)accum;
        }
    }

    apu->elapsed_cycles = clocks;
}

void apu_reset(void)
{
    uint32_t address;

    apu->elapsed_cycles = 0;
    memset(apu->queue, 0, sizeof(apu->queue));
    apu->q_head = apu->q_tail = 0;

    for (address = 0x4000U; address <= 0x4013U; address++)
    {
        apu_regwrite(address, 0);
    }
    apu_regwrite(0x4015U, 0x00U);

    if (apu->ext)
        apu->ext->reset();
}

static void apu_build_luts(int num_samples)
{
    int i;
    for (i = 0; i < 16; i++)
        apu->decay_lut[i] = num_samples * (i + 1);

    for (i = 0; i < 32; i++)
        apu->vbl_lut[i] = vbl_length[i] * num_samples;

    for (i = 0; i < 128; i++)
        apu->trilength_lut[i] = (i * num_samples) / 4;
}

void apu_setparams(int sample_rate, int refresh_rate, int frag_size, int sample_bits)
{
    (void)frag_size;
    apu->sample_rate  = sample_rate;
    apu->refresh_rate = refresh_rate;
    apu->sample_bits  = sample_bits;
    apu->num_samples  = sample_rate / refresh_rate;
    apu->cycle_rate   = (int)(APU_BASEFREQ * 65536.0 / (double)sample_rate);

    apu_build_luts(apu->num_samples);

    if (apu->ext)
        apu->ext->paramschanged();
}

void apu_init(void)
{
    int channel;
    memset(apu, 0, sizeof(apu_t));

    apu->rectangle[0].sweep_complement = TRUE;
    apu->rectangle[1].sweep_complement = FALSE;
    apu->ext = NULL;

    apu_setparams(APU_SAMPLE_RATE, 60, 0, 16);
    apu_reset();

    for (channel = 0; channel < 6; channel++)
    {
        apu_setchan(channel, TRUE);
    }
    apu->filter_type = APU_FILTER_LOWPASS;
}

void apu_soundoutput(void)
{
    uint16_t i;

    apu_process(wave_buffers, APU_PCMBUF_SIZE);

    /* Suppress constant non-zero DC hum when a game pauses without muting channels */
    for (i = 0; i < 30 && (i + 1) < APU_PCMBUF_SIZE; i++)
    {
        if (wave_buffers[i] != wave_buffers[i + 1])
            break;
    }
    if (i == 30 && wave_buffers[30] != 0)
    {
        memset(wave_buffers, 0, APU_PCMBUF_SIZE * sizeof(int16_t));
    }

    /* Fixed: Reset BOTH CPU frame clock counter AND apu->elapsed_cycles together! */
    clocks              = 0;
    apu->elapsed_cycles = 0;

    nes_port_audio_output(wave_buffers, APU_PCMBUF_SIZE);
}

#else /* !NES_ENABLE_SOUND */

/* Silent-mode stubs so CPU bus ($4000-$4017) links with zero APU memory footprint */
uint8_t Apu_Read4015(uint32_t address)              { (void)address; return 0; }
void    Apu_Write(uint8_t value, uint32_t address)  { (void)value; (void)address; }
void    Apu_Write4015(uint8_t value, uint32_t addr) { (void)value; (void)addr; }
void    Apu_Write4017(uint8_t value, uint32_t addr) { (void)value; (void)addr; }
void    apu_init(void)                              {}
void    apu_soundoutput(void)                       { clocks = 0; }

#endif /* NES_ENABLE_SOUND */
