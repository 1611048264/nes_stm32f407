/* Included by nes_mapper.c - Fixed Konami VRC3 16-bit IRQ counter bug */

static uint8_t  map73_irq_enabled = 0;
static uint32_t map73_irq_counter = 0;

void MAP73_Reset(void)
{
    map73_irq_enabled = 0;
    map73_irq_counter = 0;
}

void MAP73_MemoryWrite(uint16 addr, uint8 data)
{
    switch (addr & 0xF000U)
    {
        case 0x8000U:
            map73_irq_counter = (map73_irq_counter & 0xFFF0U) | (uint32_t)(data & 0x0FU);
            break;

        case 0x9000U:
            map73_irq_counter = (map73_irq_counter & 0xFF0FU) | ((uint32_t)(data & 0x0FU) << 4);
            break;

        case 0xA000U:
            map73_irq_counter = (map73_irq_counter & 0xF0FFU) | ((uint32_t)(data & 0x0FU) << 8);
            break;

        case 0xB000U:
            map73_irq_counter = (map73_irq_counter & 0x0FFFU) | ((uint32_t)(data & 0x0FU) << 12);
            break;

        case 0xC000U:
            map73_irq_enabled = data;
            break;

        case 0xF000U:
            set_CPU_bank4(data * 2 + 0);
            set_CPU_bank5(data * 2 + 1);
            break;

        default:
            break;
    }
}

void MAP73_HSync(int scanline)
{
    (void)scanline;
    if (map73_irq_enabled & 0x02U)
    {
        if (map73_irq_counter > (0xFFFFU - 114U))
        {
            CPU_IRQ;
            map73_irq_enabled = 0;
        }
        else
        {
            map73_irq_counter += 114U;
        }
    }
}

void MAP73_Init(void)
{
    NES_Mapper->Reset = MAP73_Reset;
    NES_Mapper->Write = MAP73_MemoryWrite;
    NES_Mapper->HSync = MAP73_HSync;
}
