/**
 * @file    wm8978.c
 * @brief   Wolfson WM8978 / WM8978G Stereo Audio Codec Driver for ALIENTEK STM32F407 Explorer
 * @details - Control Interface: 2-wire I2C on PB8 (SCL) / PB9 (SDA), 7-bit addr 0x1A
 *          - Audio Interface  : I2S2 Slave (PB12 LRCK, PB13 BCLK, PC3 DACDAT, PC6 MCLK)
 *          - Outputs          : LOUT1/ROUT1 Stereo Headphone + LOUT2/ROUT2 BTL 1W Onboard Speaker
 */

#include "./BSP/WM8978/wm8978.h"
#include "./BSP/IIC/myiic.h"

/*
 * WM8978 58-register (R0..R57) 9-bit local shadow cache (factory reset defaults).
 * WM8978 2-wire I2C control port is write-only, so bit-modify operations read this shadow table.
 */
static const uint16_t WM8978_REGVAL_DEFAULT[58] = {
    0x0000, 0x0000, 0x0000, 0x0000, 0x0050, 0x0000, 0x0140, 0x0000,
    0x0000, 0x0000, 0x0000, 0x00FF, 0x00FF, 0x0000, 0x0100, 0x00FF,
    0x00FF, 0x0000, 0x012C, 0x002C, 0x002C, 0x002C, 0x002C, 0x0000,
    0x0032, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0038, 0x000B, 0x0032, 0x0000, 0x0008, 0x000C, 0x0093, 0x00E9,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0003, 0x0010, 0x0010, 0x0100,
    0x0100, 0x0002, 0x0001, 0x0001, 0x0039, 0x0039, 0x0039, 0x0039,
    0x0001, 0x0001
};

static uint16_t s_wm8978_reg_tbl[58];

/**
 * @brief   Write a 9-bit register on WM8978G over 2-wire I2C
 *          Byte 1: [7:1] = reg[6:0], [0] = val[8]
 *          Byte 2: [7:0] = val[7:0]
 * @retval  0 on ACK success, non-zero on NACK
 */
uint8_t wm8978_write_reg(uint8_t reg, uint16_t val)
{
    if (reg >= 58U)
    {
        return 4U;
    }

    iic_start();
    iic_send_byte((uint8_t)((WM8978_ADDR << 1) | 0U));
    if (iic_wait_ack())
    {
        iic_stop();
        return 1U;
    }

    iic_send_byte((uint8_t)((reg << 1) | ((val >> 8) & 0x01U)));
    if (iic_wait_ack())
    {
        iic_stop();
        return 2U;
    }

    iic_send_byte((uint8_t)(val & 0xFFU));
    if (iic_wait_ack())
    {
        iic_stop();
        return 3U;
    }

    iic_stop();
    s_wm8978_reg_tbl[reg] = (uint16_t)(val & 0x01FFU);
    return 0U;
}

uint16_t wm8978_read_reg(uint8_t reg)
{
    return (reg < 58U) ? s_wm8978_reg_tbl[reg] : 0U;
}

/**
 * @brief   Probe & initialize WM8978G
 * @retval  0 if WM8978G detected and initialized, 1 if absent
 */
uint8_t wm8978_init(void)
{
    uint8_t i;
    uint8_t res;

    for (i = 0; i < 58U; i++)
    {
        s_wm8978_reg_tbl[i] = WM8978_REGVAL_DEFAULT[i];
    }

    iic_init();

    /* R0: Software Reset — also serves as hardware I2C ACK presence probe at 0x1A */
    res = wm8978_write_reg(0, 0x0000);
    if (res != 0U)
    {
        return 1U;
    }

    /* R1: MICBEN=1, BIASEN=1, VMIDSEL=11b (5kOhm reference for fast low-noise startup) */
    wm8978_write_reg(1, 0x001B);
    /* R2: ROUT1EN=1, LOUT1EN=1 (enable headphone outputs), BOOSTENR/L=1 */
    wm8978_write_reg(2, 0x01B0);
    /* R3: LOUT2EN=1, ROUT2EN=1 (enable speaker outputs), RMIXEN=1, LMIXEN=1 */
    wm8978_write_reg(3, 0x006C);
    /* R6: CLKSEL=0 (external MCLK from STM32 PC6), MS=0 (WM8978 in I2S Slave mode) */
    wm8978_write_reg(6, 0x0000);
    /* R43: INVROUT2=1 (invert ROUT2 to drive onboard BTL loudspeaker differentially!) */
    wm8978_write_reg(43, 1U << 4);
    /* R47/R48: Mute MIC/AUX PGA boost by default to keep playback floor silent */
    wm8978_write_reg(47, 0x0000);
    wm8978_write_reg(48, 0x0000);
    /* R49: TSDEN=1 (thermal shutdown protection) + SPKBOOST=1 (1.5x BTL speaker boost) */
    wm8978_write_reg(49, (1U << 1) | (1U << 2));
    /* R10: DACOSR128=1 (128x DAC oversampling for best audio SNR) */
    wm8978_write_reg(10, 1U << 3);

    /* Mute outputs initially to prevent power-on pop */
    wm8978_hpvol_set(0, 0);
    wm8978_spkvol_set(0);
    return 0U;
}

/**
 * @brief   Enable/disable WM8978G DAC and ADC blocks
 */
void wm8978_adda_cfg(uint8_t dacen, uint8_t adcen)
{
    uint16_t regval;

    /* R3[1:0]: DACENR, DACENL */
    regval = wm8978_read_reg(3);
    if (dacen) regval |= 3U << 0;
    else       regval &= (uint16_t)~(3U << 0);
    wm8978_write_reg(3, regval);

    /* R2[1:0]: ADCENR, ADCENL */
    regval = wm8978_read_reg(2);
    if (adcen) regval |= 3U << 0;
    else       regval &= (uint16_t)~(3U << 0);
    wm8978_write_reg(2, regval);
}

/**
 * @brief   Configure analog input channels (MIC / LINEIN / AUX)
 */
void wm8978_input_cfg(uint8_t micen, uint8_t lineinen, uint8_t auxen)
{
    uint16_t regval;

    /* R2[3:2]: INPPGAENR, INPPGAENL */
    regval = wm8978_read_reg(2);
    if (micen) regval |= 3U << 2;
    else       regval &= (uint16_t)~(3U << 2);
    wm8978_write_reg(2, regval);

    /* R44: Input Ctrl */
    regval = wm8978_read_reg(44);
    if (micen) regval |= (3U << 4) | (3U << 0);
    else       regval &= (uint16_t)~((3U << 4) | (3U << 0));
    wm8978_write_reg(44, regval);

    /* R47/R48: Left/Right ADC Boost (LINEIN L2/R2 & AUX) */
    regval = 0U;
    if (lineinen) regval |= (5U << 4);
    if (auxen)    regval |= (5U << 0);
    wm8978_write_reg(47, regval);
    wm8978_write_reg(48, regval);
}

/**
 * @brief   Configure output mixer routing (DAC -> LMIX/RMIX, Bypass)
 */
void wm8978_output_cfg(uint8_t dacen, uint8_t bpsen)
{
    uint16_t regval = 0U;
    if (dacen) regval |= 1U << 0;   /* DACL2LMIX / DACR2RMIX */
    if (bpsen)
    {
        regval |= 1U << 1;          /* BYPL2LMIX / BYPR2RMIX */
        regval |= 5U << 2;          /* 0dB bypass gain */
    }
    wm8978_write_reg(50, regval);
    wm8978_write_reg(51, regval);
}

/**
 * @brief   Configure WM8978G digital audio interface
 * @param   fmt: 0=Right-Justified, 1=Left-Justified, 2=Philips I2S, 3=PCM/DSP
 * @param   len: 0=16-bit, 1=20-bit, 2=24-bit, 3=32-bit
 */
void wm8978_i2s_cfg(uint8_t fmt, uint8_t len)
{
    fmt &= 0x03U;
    len &= 0x03U;
    wm8978_write_reg(4, (uint16_t)((fmt << 3) | (len << 5)));
}

/**
 * @brief   Set LOUT1/ROUT1 stereo headphone volume (0..63, 0 = hardware mute)
 */
void wm8978_hpvol_set(uint8_t voll, uint8_t volr)
{
    voll &= 0x3FU;
    volr &= 0x3FU;
    if (voll == 0U) voll |= 1U << 6;    /* LOUT1MUTE */
    if (volr == 0U) volr |= 1U << 6;    /* ROUT1MUTE */

    wm8978_write_reg(52, voll);
    wm8978_write_reg(53, (uint16_t)(volr | (1U << 8))); /* HPVU=1 simultaneous L/R latch */
}

/**
 * @brief   Set LOUT2/ROUT2 BTL onboard speaker volume (0..63, 0 = hardware mute)
 */
void wm8978_spkvol_set(uint8_t volx)
{
    volx &= 0x3FU;
    if (volx == 0U) volx |= 1U << 6;    /* LOUT2MUTE / ROUT2MUTE */

    wm8978_write_reg(54, volx);
    wm8978_write_reg(55, (uint16_t)(volx | (1U << 8))); /* SPKVU=1 simultaneous BTL latch */
}

/**
 * @brief   Unified 0..30 UI volume mapping to WM8978G 0..63 dB-linear hardware gain
 *          0 -> Mute; 1..30 -> 28..63 (-29dB .. +6dB; default 22/30 -> 53 = -4dB)
 */
void wm8978_vol_set_0_30(uint8_t vol_0_30)
{
    uint8_t hw_vol;
    if (vol_0_30 == 0U)
    {
        hw_vol = 0U;
    }
    else
    {
        if (vol_0_30 > 30U) vol_0_30 = 30U;
        hw_vol = (uint8_t)(27U + ((uint16_t)vol_0_30 * 36U) / 30U);
    }
    wm8978_hpvol_set(hw_vol, hw_vol);
    wm8978_spkvol_set(hw_vol);
}
