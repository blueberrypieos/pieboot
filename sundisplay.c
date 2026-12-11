/* SPDX-License-Identifier: BSD-2-Clause */
#include "sundisplay.h"
#include "rgbpanel.h"
#include "fallback.h"

#define CCU_BASE                        0x03001000ull
#define DE_BASE                         0x01000000ull
#define TCON_TOP_BASE                   0x06510000ull
#define TCON_BASE                       0x06511000ull
#define SYSCON_BASE                     0x03000000ull
#define SYSCON_SRAM_C                   0x04u
#define SRAM_C_CPU                      (1u << 24)
#define IOMMU_BASE                      0x030f0000ull
#define PWM_BASE                        0x0300a000ull

#define CCU_VIDEO_PLL                   0x040
#define CCU_DE_PLL                      0x060
#define PLL_ENABLE                      (1u << 31)
#define PLL_LOCK_ENABLE                 (1u << 29)
#define PLL_LOCK                        (1u << 28)
#define PLL_OUTPUT                      (1u << 27)
#define PLL_SDM                         (1u << 24)
#define PLL_N                           (0xffu << 8)
#define PLL_DIVIDERS                    3u
#define VIDEO_PLL_N                     48u
#define DE_PLL_N                        25u
#define OSC_KHZ                         24000u
#define VIDEO_POSTDIV                   4u
#define LCD_DIVIDER                     12u
#define PIXEL_KHZ                       (OSC_KHZ * VIDEO_PLL_N / VIDEO_POSTDIV / LCD_DIVIDER)
#define CCU_DE_CLOCK                    0x600
#define CCU_DE_BUS                      0x60c
#define CCU_DEINTERLACE_CLOCK            0x620
#define CCU_G2D_CLOCK                    0x630
#define CCU_IOMMU_BUS                    0x7bc
#define CCU_PWM_BUS                      0x7ac
#define CCU_HDMI_CLOCK                   0xb00
#define CCU_TOP_BUS                     0xb5c
#define CCU_LCD0_CLOCK                  0xb60
#define CCU_LCD1_CLOCK                  0xb64
#define CCU_LCD0_BUS                    0xb7c
#define CCU_TV0_CLOCK                   0xb80
#define CCU_TV1_CLOCK                   0xb84
#define MODULE_ENABLE                   (1u << 31)
#define BUS_ENABLE                      1u
#define BUS_RESET_N                     (1u << 16)

#define DE33_CLOCK_GATE                 0x008000u
#define DE33_RESET_N                    0x008004u
#define DE33_MBUS                       0x008008u
#define DE33_CHANNEL_OWNER              0x008024u
#define DE33_OWNER_MASK                 0x003f0003u
#define DE33_PORT_SELECT                0x008028u
#define DE33_PORTS                      0x0000a980u
#define DE33_RTMX_OFFSET                0x008100u
#define DE33_LAYERS_OFFSET              0x100000u
#define DE33_DISPLAY_OFFSET             0x280000u
#define DE33_CHANNEL_STRIDE             0x020000u
#define DE33_CHANNEL_OFFSET             0x001000u
#define DE33_SCALER_OFFSET              0x004000u
#define DE33_CCSC_OFFSET                0x000800u
#define DE33_CCSC_WORDS                 16u
#define DE33_CCSC_UNITY                 0x00020000u
#define DE33_UI_CHANNEL                 6u
#define DE33_UI_ROUTE                   1u
#define DE33_VI_LAYER_STRIDE            0x30u
#define DE33_UI_LAYER_STRIDE            0x20u
#define MIXER_CONTROL                   0x00
#define MIXER_SIZE                      0x08
#define MIXER_CLOCK                     0x0c
#define BLENDER_OFFSET                  0x1000
#define BLEND_PIPES                     0x00
#define BLEND_FILL                      0x04
#define BLEND_INPUT_SIZE                0x08
#define BLEND_COORD                     0x0c
#define BLEND_ROUTE                     0x80
#define BLEND_PREMULTIPLY               0x84
#define BLEND_BACKGROUND                0x88
#define BLEND_SIZE                      0x8c
#define BLEND_MODE                      0x90
#define BLEND_COLORKEY                  0xb0
#define BLEND_OUTPUT                    0xfc
#define BLEND_SOURCE_OVER               0x03010301u
#define FMT_OFFSET                     0x5000
#define FMT_WORDS                      11u
#define FMT_RGB_LIMIT                   0x0fff0000u
#define KSC_OFFSET                     0x8000
#define LAYER_ATTR                      0x00
#define LAYER_SIZE                      0x04
#define LAYER_COORD                     0x08
#define LAYER_PITCH                     0x0c
#define LAYER_TOP                       0x10
#define LAYER_BOTTOM                    0x14
#define UI_TOP_HIGH                     0x80
#define UI_BOTTOM_HIGH                  0x84
#define UI_SIZE                         0x88
#define UI_XRGB8888                     (4u << 8)
#define UI_LAYER_ALPHA                  (1u << 1)
#define UI_OPAQUE                       (0xffu << 24)
#define UI_OPAQUE_INTERNAL              (1u << 16)

#define TOP_CONTROL                    0x00
#define TOP_RGB_LCD1                    (1u << 15)
#define TOP_LCD0_GPIO_DISABLE           (1u << 8)
#define TOP_PORT_SELECT                 0x1c
#define TOP_DE0_PORT                    0xfu
#define TOP_DE1_PORT                    (0xfu << 4)
#define TOP_DE1_PARK                    (1u << 4)
#define TOP_GATE_SOURCE                 0x20

#define TCON_CONTROL                    0x00
#define TCON_INTERRUPTS0                0x04
#define TCON_INTERRUPTS1                0x08
#define TCON_FRM                        0x10
#define TCON_FRM_SEED                   0x14
#define TCON_FRM_TABLE                  0x2c
#define TCON_LCD_CONTROL                0x40
#define TCON_DCLK                       0x44
#define TCON_ACTIVE                     0x48
#define TCON_HORIZONTAL                 0x4c
#define TCON_VERTICAL                   0x50
#define TCON_SYNC                       0x54
#define TCON_HV                         0x58
#define TCON_CPU                        0x60
#define TCON_LVDS                       0x84
#define TCON_POLARITY                   0x88
#define TCON_TRISTATE                   0x8c
#define TCON_OTHER_CONTROL              0x90
#define TCON_OTHER_POLARITY             0xf0
#define TCON_DEBUG                      0xfc
#define TCON_CMAP                       0x180
#define TCON_SAFE_PERIOD                0x1f0
#define TCON_FSYNC                      0x23c
#define TCON_FSYNC_ACTIVE               0x240
#define TCON_CLEAR_FIRST                0x330
#define TCON_CLEAR_LAST                 0x340
#define TCON_LCD_LINE_SHIFT             16u
#define TCON_LCD_LINE_MASK              0xfffu
#define TCON_ENABLE                     (1u << 31)
#define TCON_GAMMA_ENABLE               (1u << 30)
#define TCON_DCLK_GATES                 (0xfu << 28)
#define TCON_DCLK_DIVIDER                0x7fu
#define TCON_MIN_DELAY                  10u
#define TCON_MAX_DELAY                  31u
#define TCON_DELAY_RESERVE              8u
#define TCON_SAFE_CYCLES_PER_MHZ        15u
#define TCON_SEED_MASK                  0x1fffu
#define IOMMU_ENABLE                    0x20

#define PIO_BANK_STRIDE                 0x24
#define PIO_DATA                        0x10
#define PIO_GPIO_OUT                    1u
#define PIO_LCD0                        2u
#define BACKLIGHT_BANK                  3u
#define BACKLIGHT_PIN                   28u
#define PIO_PWM0                        2u
#define BACKLIGHT_RATE_HZ                50000u
#define BACKLIGHT_DUTY_PERCENT           50u
#define PWM_OSC_HZ                      (OSC_KHZ * 1000u)
#define PWM_PERIOD_CYCLES               (PWM_OSC_HZ / BACKLIGHT_RATE_HZ)
#define PWM_ACTIVE_CYCLES               (PWM_PERIOD_CYCLES * BACKLIGHT_DUTY_PERCENT / 100u)
#define PWM_PCCR01                      0x20
#define PWM_PAIR_CONTROL                0x1ffu
#define PWM_PAIR_GATE                   (1u << 4)
#define PWM_PER                         0x40
#define PWM0_ENABLE                     1u
#define PWM1_ENABLE                     (1u << 1)
#define PWM_PCR0                        0x60
#define PWM_CONTROL_WRITABLE            0x7ffu
#define PWM_ACTIVE_HIGH                 (1u << 8)
#define PWM_PERIOD_BUSY                 (1u << 11)
#define PWM_PPR0                        0x64
#define PWM_READY_TIMEOUT_US            1000u
#define PLL_TIMEOUT_US                  20000u
#define PLL_STOP_US                     2u
#define SPI_HALF_US                     1u
#define UNDO_MAX                        192u

_Static_assert(PWM_OSC_HZ % BACKLIGHT_RATE_HZ == 0, "PWM frequency must divide OSC24M exactly");
_Static_assert(PWM_PERIOD_CYCLES > 0 && PWM_PERIOD_CYCLES <= 65536, "PWM period must fit PPR");
_Static_assert(BACKLIGHT_DUTY_PERCENT > 0 && BACKLIGHT_DUTY_PERCENT < 100, "PWM duty must be between 0 and 100");
_Static_assert(PWM_PERIOD_CYCLES * BACKLIGHT_DUTY_PERCENT % 100 == 0, "PWM duty must have an exact cycle count");

struct sun_saved {
	uint64_t addr;
	uint32_t value, mask;
};

struct sun_run {
	struct sun_saved saved[UNDO_MAX];
	unsigned count;
	bool lost, verbose, pwm_clocked;
	struct rgb_panel panel;
};

static uint32_t
reg_read(uint64_t addr)
{
#ifdef SUNDISPLAY_TEST
	return sun_test_read(addr);
#else
	return *(volatile uint32_t *)(uintptr_t)addr;
#endif
}

static void
reg_write(uint64_t addr, uint32_t value)
{
#ifdef SUNDISPLAY_TEST
	sun_test_write(addr, value);
#else
	*(volatile uint32_t *)(uintptr_t)addr = value;
#endif
	dsb_sy();
}

static void
trace_write(const struct sun_run *r, uint64_t addr, uint32_t value)
{
	if (r->verbose && (addr == CCU_BASE + CCU_PWM_BUS || (addr >= PWM_BASE && addr < PWM_BASE + 0x400))) {
		printf("pieboot: H700 LCD: PWM write 0x%lx = 0x%08x\n", addr, value);
	}
	reg_write(addr, value);
}

static void
change(struct sun_run *r, uint64_t addr, uint32_t mask, uint32_t value)
{
	if (r->lost) {
		return;
	}
	unsigned i = 0;
	while (i < r->count && r->saved[i].addr != addr) {
		i++;
	}
	uint32_t found = reg_read(addr);
	if (i == r->count) {
		if (r->count == UNDO_MAX) {
			r->lost = true;
			return;
		}
		r->saved[r->count++] = (struct sun_saved){ addr, found, 0 };
	}
	r->saved[i].mask |= mask;
	trace_write(r, addr, (found & ~mask) | (value & mask));
}

static void
set_reg(struct sun_run *r, uint64_t addr, uint32_t value)
{
	change(r, addr, UINT32_MAX, value);
}

static void
delay_us(uint64_t us)
{
	uint64_t ticks = (read_cntfrq() * us + 999999) / 1000000;
	uint64_t start = read_cntpct();
	while (read_cntpct() - start < ticks) {
	}
}

static bool
pll_locked(uint64_t addr)
{
	uint64_t start = read_cntpct(), ticks = read_cntfrq() * PLL_TIMEOUT_US / 1000000;
	do {
		if (reg_read(addr) & PLL_LOCK) {
			return true;
		}
	} while (read_cntpct() - start < ticks);
	return false;
}

static void
step(const struct sun_run *r, const char *name)
{
	if (!r->verbose) {
		return;
	}
	printf("pieboot: H700 LCD: %s; PLL video0 0x%08x, DE 0x%08x\n", name,
	    reg_read(CCU_BASE + CCU_VIDEO_PLL), reg_read(CCU_BASE + CCU_DE_PLL));
	printf("pieboot: H700 LCD: clocks DE 0x%08x LCD0 0x%08x; bus/reset DE 0x%08x TOP 0x%08x LCD 0x%08x\n",
	    reg_read(CCU_BASE + CCU_DE_CLOCK), reg_read(CCU_BASE + CCU_LCD0_CLOCK), reg_read(CCU_BASE + CCU_DE_BUS),
	    reg_read(CCU_BASE + CCU_TOP_BUS), reg_read(CCU_BASE + CCU_LCD0_BUS));
	dsb_sy();
}

static void
pin_level(struct sun_run *r, struct rgb_gpio pin, bool high)
{
	change(r, RGB_PIO_BASE + pin.bank * PIO_BANK_STRIDE + PIO_DATA, 1u << pin.pin, high ? 1u << pin.pin : 0);
}

static void
pin_function(struct sun_run *r, struct rgb_gpio pin, unsigned function)
{
	unsigned shift = 4 * (pin.pin % 8);
	change(r, RGB_PIO_BASE + pin.bank * PIO_BANK_STRIDE + 4 * (pin.pin / 8), 0xfu << shift, function << shift);
}

static const struct rgb_gpio backlight = { BACKLIGHT_BANK, BACKLIGHT_PIN, false };

static void
backlight_low(struct sun_run *r)
{
	pin_level(r, backlight, false);
	pin_function(r, backlight, PIO_GPIO_OUT);
}

static const char *
backlight_prepare(struct sun_run *r)
{
	backlight_low(r);
	change(r, CCU_BASE + CCU_PWM_BUS, BUS_ENABLE | BUS_RESET_N, BUS_ENABLE | BUS_RESET_N);
	if (r->lost || (reg_read(CCU_BASE + CCU_PWM_BUS) & (BUS_ENABLE | BUS_RESET_N)) !=
	    (BUS_ENABLE | BUS_RESET_N)) {
		return "the PWM bus clock or reset did not enable";
	}
	r->pwm_clocked = true;
	change(r, PWM_BASE + PWM_PER, PWM0_ENABLE, 0);
	return (reg_read(PWM_BASE + PWM_PER) & PWM0_ENABLE) ? "PWM0 did not disable" : NULL;
}

static bool
pwm_ready(void)
{
	uint64_t start = read_cntpct(), ticks = read_cntfrq() * PWM_READY_TIMEOUT_US / 1000000;
	do {
		if (!(reg_read(PWM_BASE + PWM_PCR0) & PWM_PERIOD_BUSY)) {
			return true;
		}
	} while (read_cntpct() - start < ticks);
	return false;
}

static const char *
backlight_on(struct sun_run *r)
{
	if (reg_read(PWM_BASE + PWM_PER) & PWM1_ENABLE) {
		return "PWM1 uses the shared PWM0 clock configuration";
	}
	change(r, PWM_BASE + PWM_PCCR01, PWM_PAIR_CONTROL, PWM_PAIR_GATE);
	if ((reg_read(PWM_BASE + PWM_PCCR01) & PWM_PAIR_CONTROL) != PWM_PAIR_GATE) {
		return "the PWM0 clock configuration did not take effect";
	}
	if (!pwm_ready()) {
		return "PWM0 period register stayed busy before configuration";
	}
	change(r, PWM_BASE + PWM_PCR0, PWM_CONTROL_WRITABLE, PWM_ACTIVE_HIGH);
	uint32_t period = (PWM_PERIOD_CYCLES - 1) << 16 | PWM_ACTIVE_CYCLES;
	set_reg(r, PWM_BASE + PWM_PPR0, period);
	if (!pwm_ready()) {
		return "PWM0 period register stayed busy after configuration";
	}
	if ((reg_read(PWM_BASE + PWM_PCR0) & PWM_CONTROL_WRITABLE) != PWM_ACTIVE_HIGH ||
	    reg_read(PWM_BASE + PWM_PPR0) != period || r->lost) {
		return "the PWM0 period or control did not take effect";
	}
	change(r, PWM_BASE + PWM_PER, PWM0_ENABLE, PWM0_ENABLE);
	if (!(reg_read(PWM_BASE + PWM_PER) & PWM0_ENABLE) || r->lost) {
		return "PWM0 did not enable";
	}
	pin_function(r, backlight, PIO_PWM0);
	uint64_t cfg = RGB_PIO_BASE + BACKLIGHT_BANK * PIO_BANK_STRIDE + 4 * (BACKLIGHT_PIN / 8);
	if (((reg_read(cfg) >> (4 * (BACKLIGHT_PIN % 8))) & 0xf) != PIO_PWM0 || r->lost) {
		return "PD28 did not switch to PWM0";
	}
	return NULL;
}

static void
restore(struct sun_run *r)
{
	step(r, "failure: backlight low, output off, restoring registers");
	backlight_low(r);
	if (r->pwm_clocked) {
		trace_write(r, PWM_BASE + PWM_PER, reg_read(PWM_BASE + PWM_PER) & ~PWM0_ENABLE);
	}
	for (unsigned i = 0; i < r->count; i++) {
		uint64_t addr = r->saved[i].addr;
		if (addr == TCON_BASE + TCON_TRISTATE) {
			reg_write(addr, UINT32_MAX);
		} else if (addr == TCON_BASE + TCON_CONTROL || addr == TCON_BASE + TCON_LCD_CONTROL) {
			reg_write(addr, reg_read(addr) & ~TCON_ENABLE);
		} else if (addr == DE_BASE + DE33_RTMX_OFFSET + MIXER_CONTROL) {
			reg_write(addr, reg_read(addr) & ~1u);
		}
	}
	bool video_failed = false, de_failed = false;
	for (unsigned i = r->count; i > 0;) {
		struct sun_saved s = r->saved[--i];
		if (s.addr == TCON_BASE + TCON_CONTROL || s.addr == TCON_BASE + TCON_LCD_CONTROL) {
			s.value &= ~TCON_ENABLE;
		} else if (s.addr == TCON_BASE + TCON_TRISTATE) {
			s.value = UINT32_MAX;
		} else if (s.addr == PWM_BASE + PWM_PER) {
			s.value &= ~PWM0_ENABLE;
		} else if ((s.addr == CCU_BASE + CCU_LCD0_CLOCK && video_failed) ||
		    (s.addr == CCU_BASE + CCU_DE_CLOCK && de_failed)) {
			s.value &= ~MODULE_ENABLE;
		}
		if (s.addr == PWM_BASE + PWM_PPR0 && !pwm_ready()) {
			printf("pieboot: H700 LCD: saved PWM0 period stayed busy; channel left off\n");
			continue;
		}
		trace_write(r, s.addr, (reg_read(s.addr) & ~s.mask) | (s.value & s.mask));
		if ((s.addr == CCU_BASE + CCU_VIDEO_PLL || s.addr == CCU_BASE + CCU_DE_PLL) &&
		    (s.value & PLL_ENABLE) && !pll_locked(s.addr)) {
			printf("pieboot: H700 LCD: saved PLL at 0x%lx did not relock; its module left gated\n", s.addr);
			video_failed |= s.addr == CCU_BASE + CCU_VIDEO_PLL;
			de_failed |= s.addr == CCU_BASE + CCU_DE_PLL;
		}
	}
	step(r, "registers restored; panel left dark");
}

static bool
pll_start(struct sun_run *r, unsigned offset, unsigned multiplier)
{
	uint64_t addr = CCU_BASE + offset;
	change(r, addr, PLL_ENABLE, 0);
	delay_us(PLL_STOP_US);
	change(r, addr, PLL_N | PLL_DIVIDERS | PLL_ENABLE | PLL_LOCK_ENABLE | PLL_OUTPUT | PLL_SDM,
	    (multiplier - 1) << 8 | PLL_ENABLE | PLL_LOCK_ENABLE | PLL_OUTPUT);
	return !r->lost && pll_locked(addr) &&
	    (reg_read(addr) & (PLL_ENABLE | PLL_OUTPUT | PLL_SDM)) == (PLL_ENABLE | PLL_OUTPUT);
}

static const char *
clock_users(void)
{
	static const unsigned outputs[] = { CCU_LCD1_CLOCK, CCU_TV0_CLOCK, CCU_TV1_CLOCK, CCU_HDMI_CLOCK };
	for (unsigned i = 0; i < sizeof(outputs) / sizeof(outputs[0]); i++) {
		uint32_t clock = reg_read(CCU_BASE + outputs[i]);
		unsigned mux_mask = outputs[i] == CCU_HDMI_CLOCK ? 3 : 7;
		if ((clock & MODULE_ENABLE) && ((clock >> 24) & mux_mask) < 2) {
			return "another output uses PLL_VIDEO0";
		}
	}
	static const unsigned users[] = { CCU_DEINTERLACE_CLOCK, CCU_G2D_CLOCK };
	for (unsigned i = 0; i < sizeof(users) / sizeof(users[0]); i++) {
		uint32_t clock = reg_read(CCU_BASE + users[i]);
		if ((clock & MODULE_ENABLE) && !(clock & (1u << 24))) {
			return "another engine uses PLL_DE";
		}
	}
	uint32_t iommu_bus = reg_read(CCU_BASE + CCU_IOMMU_BUS);
	if (!(iommu_bus & BUS_RESET_N)) {
		return NULL;
	}
	if (!(iommu_bus & BUS_ENABLE)) {
		return "the IOMMU is out of reset with its bus clock off; its state cannot be read";
	}
	if (reg_read(IOMMU_BASE + IOMMU_ENABLE) & 1) {
		return "the IOMMU is enabled; direct DE addresses are not safe";
	}
	return NULL;
}

static const char *
clocks_start(struct sun_run *r)
{
	step(r, "clocks: gate modules before setting PLL_DE=600 MHz and PLL_VIDEO0=288 MHz");
	change(r, CCU_BASE + CCU_DE_CLOCK, MODULE_ENABLE, 0);
	change(r, CCU_BASE + CCU_LCD0_CLOCK, MODULE_ENABLE, 0);
	if (!pll_start(r, CCU_DE_PLL, DE_PLL_N)) {
		return "PLL_DE did not lock in integer mode within 20 ms";
	}
	if (!pll_start(r, CCU_VIDEO_PLL, VIDEO_PLL_N)) {
		return "PLL_VIDEO0 did not lock in integer mode within 20 ms";
	}
	step(r, "clocks: DE bus/reset, module and DE33 clock block");
	change(r, CCU_BASE + CCU_DE_CLOCK, MODULE_ENABLE | (1u << 24) | 0xfu, MODULE_ENABLE);
	change(r, CCU_BASE + CCU_DE_BUS, BUS_ENABLE | BUS_RESET_N, BUS_ENABLE | BUS_RESET_N);
	if (!(reg_read(CCU_BASE + CCU_DE_CLOCK) & MODULE_ENABLE) ||
	    (reg_read(CCU_BASE + CCU_DE_BUS) & (BUS_ENABLE | BUS_RESET_N)) != (BUS_ENABLE | BUS_RESET_N)) {
		return "the DE bus, reset or module clock did not enable";
	}
	change(r, SYSCON_BASE + SYSCON_SRAM_C, SRAM_C_CPU, 0);
	if (reg_read(SYSCON_BASE + SYSCON_SRAM_C) & SRAM_C_CPU) {
		return "SRAM C did not switch to the DE";
	}
	change(r, DE_BASE + DE33_CLOCK_GATE, 1, 1);
	change(r, DE_BASE + DE33_RESET_N, 1, 1);
	set_reg(r, DE_BASE + DE33_MBUS, 1);
	if (!(reg_read(DE_BASE + DE33_RESET_N) & reg_read(DE_BASE + DE33_CLOCK_GATE) & 1) ||
	    reg_read(DE_BASE + DE33_MBUS) != 1) {
		return "the DE33 mixer clock or reset did not enable";
	}
	change(r, DE_BASE + DE33_CHANNEL_OWNER, DE33_OWNER_MASK, 0);
	set_reg(r, DE_BASE + DE33_PORT_SELECT, DE33_PORTS);
	step(r, "clocks: TCON_TOP and LCD0 buses, resets and module");
	change(r, CCU_BASE + CCU_TOP_BUS, BUS_ENABLE | BUS_RESET_N, BUS_ENABLE | BUS_RESET_N);
	change(r, CCU_BASE + CCU_LCD0_BUS, BUS_ENABLE | BUS_RESET_N, BUS_ENABLE | BUS_RESET_N);
	change(r, CCU_BASE + CCU_LCD0_CLOCK, MODULE_ENABLE | (7u << 24), MODULE_ENABLE);
	if ((reg_read(CCU_BASE + CCU_TOP_BUS) & (BUS_ENABLE | BUS_RESET_N)) != (BUS_ENABLE | BUS_RESET_N) ||
	    (reg_read(CCU_BASE + CCU_LCD0_BUS) & (BUS_ENABLE | BUS_RESET_N)) != (BUS_ENABLE | BUS_RESET_N) ||
	    !(reg_read(CCU_BASE + CCU_LCD0_CLOCK) & MODULE_ENABLE)) {
		return "the TCON bus, reset or module clock did not enable";
	}
	return r->lost ? "the register restore log is full" : NULL;
}

static void
mixer_start(struct sun_run *r, uint64_t framebuffer)
{
	const struct dsi_mode *m = &r->panel.mode;
	uint32_t size = ((uint32_t)m->vdisplay - 1) << 16 | (m->hdisplay - 1);
	uint64_t top = DE_BASE + DE33_RTMX_OFFSET, layers = DE_BASE + DE33_LAYERS_OFFSET;
	uint64_t blend = DE_BASE + DE33_DISPLAY_OFFSET + BLENDER_OFFSET;
	uint64_t ccsc = layers + DE33_UI_CHANNEL * DE33_CHANNEL_STRIDE + DE33_CCSC_OFFSET;
	uint64_t fmt = DE_BASE + DE33_DISPLAY_OFFSET + FMT_OFFSET;
	step(r, "DE33: UI0 at physical channel 6, blender pipe 0, other layers off");
	set_reg(r, top + MIXER_CONTROL, 0);
	set_reg(r, top + MIXER_CLOCK, 1);
	static const unsigned channels[] = { 0, 6, 7, 8 };
	for (unsigned i = 0; i < sizeof(channels) / sizeof(channels[0]); i++) {
		uint64_t channel = layers + DE33_CHANNEL_OFFSET + channels[i] * DE33_CHANNEL_STRIDE;
		unsigned stride = channels[i] ? DE33_UI_LAYER_STRIDE : DE33_VI_LAYER_STRIDE;
		for (unsigned j = 0; j < 4; j++) {
			set_reg(r, channel + stride * j + LAYER_ATTR, 0);
		}
		set_reg(r, layers + DE33_SCALER_OFFSET + channels[i] * DE33_CHANNEL_STRIDE, 0);
	}
	uint64_t ui = layers + DE33_CHANNEL_OFFSET + DE33_UI_CHANNEL * DE33_CHANNEL_STRIDE;
	set_reg(r, ui + UI_TOP_HIGH, 0);
	set_reg(r, ui + UI_BOTTOM_HIGH, 0);
	set_reg(r, ui + LAYER_TOP, (uint32_t)framebuffer);
	set_reg(r, ui + LAYER_BOTTOM, 0);
	set_reg(r, ui + LAYER_PITCH, (uint32_t)m->hdisplay * 4);
	set_reg(r, ui + LAYER_COORD, 0);
	set_reg(r, ui + LAYER_SIZE, size);
	set_reg(r, ui + UI_SIZE, size);
	set_reg(r, ui + LAYER_ATTR, UI_OPAQUE | UI_OPAQUE_INTERNAL | UI_LAYER_ALPHA | UI_XRGB8888 | 1);
	step(r, "DE33: UI6 identity CCSC");
	for (unsigned i = 0; i < DE33_CCSC_WORDS; i++) {
		uint32_t value = i == 0 ? 1 : (i == 4 || i == 9 || i == 14 ? DE33_CCSC_UNITY : 0);
		set_reg(r, ccsc + 4 * i, value);
	}
	set_reg(r, blend + BLEND_PIPES, 0);
	set_reg(r, blend + BLEND_ROUTE, DE33_UI_ROUTE);
	set_reg(r, blend + BLEND_PREMULTIPLY, 1);
	set_reg(r, blend + BLEND_BACKGROUND, 0xff000000);
	set_reg(r, blend + BLEND_FILL, 0xff000000);
	set_reg(r, blend + BLEND_INPUT_SIZE, size);
	set_reg(r, blend + BLEND_COORD, 0);
	set_reg(r, blend + BLEND_SIZE, size);
	set_reg(r, blend + BLEND_MODE, BLEND_SOURCE_OVER);
	set_reg(r, blend + BLEND_COLORKEY, 0);
	set_reg(r, blend + BLEND_OUTPUT, 0);
	set_reg(r, blend + BLEND_PIPES, (1u << 8) | 1);
	step(r, "DE33: RGB formatter and keystone bypass");
	for (unsigned i = 0; i < FMT_WORDS; i++) {
		uint32_t value = i == 0 ? 1 : (i == 1 ? size : (i >= 8 ? FMT_RGB_LIMIT : 0));
		set_reg(r, fmt + 4 * i, value);
	}
	change(r, DE_BASE + DE33_DISPLAY_OFFSET + KSC_OFFSET, 1, 0);
	set_reg(r, top + MIXER_SIZE, size);
	set_reg(r, top + MIXER_CONTROL, 1);
}

static void
timing_start(struct sun_run *r)
{
	const struct dsi_mode *m = &r->panel.mode;
	step(r, "TCON_TOP: DE0 to LCD0; LCD timing and RGB666 FRM, output tristated");
	uint32_t route = reg_read(TCON_TOP_BASE + TOP_PORT_SELECT) & ~TOP_DE0_PORT;
	if (!(route & TOP_DE1_PORT)) {
		route |= TOP_DE1_PARK;
	}
	change(r, TCON_TOP_BASE + TOP_PORT_SELECT, TOP_DE0_PORT | TOP_DE1_PORT, route);
	change(r, TCON_TOP_BASE + TOP_CONTROL, TOP_RGB_LCD1, 0);
	set_reg(r, TCON_BASE + TCON_TRISTATE, UINT32_MAX);
	change(r, TCON_BASE + TCON_CONTROL, TCON_ENABLE | TCON_GAMMA_ENABLE | 1u, 0);
	set_reg(r, TCON_BASE + TCON_LCD_CONTROL, 0);
	change(r, TCON_BASE + TCON_OTHER_CONTROL, TCON_ENABLE, 0);
	set_reg(r, TCON_BASE + TCON_INTERRUPTS0, 0);
	set_reg(r, TCON_BASE + TCON_INTERRUPTS1, 0);
	for (unsigned off = TCON_CLEAR_FIRST; off <= TCON_CLEAR_LAST; off += 4) {
		set_reg(r, TCON_BASE + off, 0);
	}
	change(r, TCON_BASE + TCON_DCLK, TCON_DCLK_GATES | TCON_DCLK_DIVIDER, TCON_DCLK_GATES | LCD_DIVIDER);
	set_reg(r, TCON_BASE + TCON_ACTIVE, ((uint32_t)m->hdisplay - 1) << 16 | (m->vdisplay - 1));
	set_reg(r, TCON_BASE + TCON_HORIZONTAL, ((uint32_t)m->htotal - 1) << 16 | (m->htotal - m->hsync_start - 1));
	set_reg(r, TCON_BASE + TCON_VERTICAL, (uint32_t)m->vtotal * 2 << 16 | (m->vtotal - m->vsync_start - 1));
	set_reg(r, TCON_BASE + TCON_SYNC, (uint32_t)(m->hsync_end - m->hsync_start - 1) << 16 |
	    (m->vsync_end - m->vsync_start - 1));
	set_reg(r, TCON_BASE + TCON_HV, 0);
	set_reg(r, TCON_BASE + TCON_CPU, 0);
	set_reg(r, TCON_BASE + TCON_LVDS, 0);
	static const uint32_t phases[] = { 0, 2u << 28, 1u << 26, (1u << 26) | (2u << 28) };
	set_reg(r, TCON_BASE + TCON_POLARITY, phases[r->panel.phase] |
	    (m->hsync_low ? 0 : 1u << 25) | (m->vsync_low ? 0 : 1u << 24));
	static const uint32_t seeds[] = { 1, 3, 5, 7, 11, 13 };
	for (unsigned i = 0; i < 6; i++) {
		change(r, TCON_BASE + TCON_FRM_SEED + 4 * i, TCON_SEED_MASK, seeds[i]);
	}
	static const uint32_t table[] = { 0x01010000, 0x15151111, 0x57575555, 0x7f7f7777 };
	for (unsigned i = 0; i < 4; i++) {
		set_reg(r, TCON_BASE + TCON_FRM_TABLE + 4 * i, table[i]);
	}
	change(r, TCON_BASE + TCON_FRM, TCON_ENABLE | 0x70u, r->panel.rgb666 ? TCON_ENABLE : 0);
	uint32_t fsync = (1u << 4) | (1u << 8) |
	    ((reg_read(TCON_BASE + TCON_OTHER_POLARITY) & (1u << 24)) ? 1u << 1 : 0) |
	    ((m->hsync_low && m->vsync_low) ? 1u << 2 : 0);
	change(r, TCON_BASE + TCON_FSYNC, (0x7ffu << 8) | 0x77u, fsync);
	uint32_t active = m->htotal >> 2;
	change(r, TCON_BASE + TCON_FSYNC_ACTIVE, 0x0fff0fffu, active << 16 | active);
	uint32_t safe = m->clock_khz / 1000 * TCON_SAFE_CYCLES_PER_MHZ;
	change(r, TCON_BASE + TCON_SAFE_PERIOD, (0x1fffu << 16) | 3u, safe << 16 | 3u);
	change(r, TCON_BASE + TCON_CMAP, TCON_ENABLE, 0);
	unsigned blank = m->vtotal - m->vdisplay;
	unsigned delay = MAX(TCON_MIN_DELAY, MIN(blank > TCON_DELAY_RESERVE ? blank - TCON_DELAY_RESERVE : 0,
	    TCON_MAX_DELAY));
	set_reg(r, TCON_BASE + TCON_LCD_CONTROL, TCON_ENABLE | delay << 4);
	change(r, TCON_BASE + TCON_CONTROL, TCON_ENABLE, TCON_ENABLE);
	if (r->verbose) {
		printf("pieboot: H700 LCD: DE33 clock 0x%08x reset 0x%08x MBUS 0x%08x; TOP ports 0x%08x gates 0x%08x\n",
		    reg_read(DE_BASE + DE33_CLOCK_GATE), reg_read(DE_BASE + DE33_RESET_N), reg_read(DE_BASE + DE33_MBUS),
		    reg_read(TCON_TOP_BASE + TOP_PORT_SELECT), reg_read(TCON_TOP_BASE + TOP_GATE_SOURCE));
		printf("pieboot: H700 LCD: DE33 owners 0x%08x ports 0x%08x; FMT 0x%08x size 0x%08x; UI6 CCSC 0x%08x\n",
		    reg_read(DE_BASE + DE33_CHANNEL_OWNER), reg_read(DE_BASE + DE33_PORT_SELECT),
		    reg_read(DE_BASE + DE33_DISPLAY_OFFSET + FMT_OFFSET),
		    reg_read(DE_BASE + DE33_DISPLAY_OFFSET + FMT_OFFSET + 4),
		    reg_read(DE_BASE + DE33_LAYERS_OFFSET + DE33_UI_CHANNEL * DE33_CHANNEL_STRIDE + DE33_CCSC_OFFSET));
	}
}

static void
serial_word(void *arg, uint16_t word)
{
	struct sun_run *r = arg;
	pin_level(r, r->panel.pins[RGB_CS], false);
	for (unsigned bit = 9; bit > 0; bit--) {
		pin_level(r, r->panel.pins[RGB_SCK], false);
		pin_level(r, r->panel.pins[RGB_SDA], (word & (1u << (bit - 1))) != 0);
		delay_us(SPI_HALF_US);
		pin_level(r, r->panel.pins[RGB_SCK], true);
		delay_us(SPI_HALF_US);
	}
	pin_level(r, r->panel.pins[RGB_CS], true);
	delay_us(SPI_HALF_US);
}

static void
serial_delay(void *arg, unsigned ms)
{
	(void)arg;
	delay_us((uint64_t)ms * 1000);
}

static bool
scan_progress(const struct dsi_mode *m, uint32_t *first, uint32_t *last)
{
	uint64_t frame_us = ((uint64_t)m->htotal * m->vtotal * 1000 + m->clock_khz - 1) / m->clock_khz;
	uint64_t frequency = read_cntfrq();
	uint64_t start = read_cntpct(), ticks = frequency * frame_us * 3 / 1000000;
	uint64_t sample_us = MIN(1000, MAX(1, frame_us / 16));
	*first = *last = (reg_read(TCON_BASE + TCON_DEBUG) >> TCON_LCD_LINE_SHIFT) & TCON_LCD_LINE_MASK;
	uint32_t previous = *first;
	for (;;) {
		uint64_t elapsed = read_cntpct() - start;
		if (elapsed >= ticks) {
			break;
		}
		uint64_t remaining_us = (ticks - elapsed) * 1000000 / frequency;
		delay_us(MIN(sample_us, MAX(1, remaining_us)));
		if (read_cntpct() - start >= ticks) {
			break;
		}
		*last = (reg_read(TCON_BASE + TCON_DEBUG) >> TCON_LCD_LINE_SHIFT) & TCON_LCD_LINE_MASK;
		if (previous < m->vtotal && *last < m->vtotal && *last != previous) {
			return true;
		}
		previous = *last;
	}
	return false;
}

static const char *
panel_start(struct sun_run *r, uint64_t framebuffer, uint64_t size)
{
	step(r, "backlight off on PD28");
	const char *why = backlight_prepare(r);
	if (why) {
		return why;
	}
	why = clocks_start(r);
	if (why) {
		return why;
	}
	step(r, "clear the framebuffer");
	dcache_clean_invalidate(framebuffer, framebuffer + size);
	memset((void *)(uintptr_t)framebuffer, 0, size);
	dsb_sy();
	mixer_start(r, framebuffer);
	timing_start(r);
	if (r->lost) {
		return "the register restore log is full";
	}
	step(r, "panel step 1: PD0-PD27 to lcd0; serial, reset and enable high; wait 30 ms");
	for (unsigned pin = 0; pin < 28; pin++) {
		pin_function(r, (struct rgb_gpio){ 3, (uint8_t)pin, false }, PIO_LCD0);
	}
	for (unsigned i = 0; i < RGB_PINS; i++) {
		pin_level(r, r->panel.pins[i], true);
		pin_function(r, r->panel.pins[i], PIO_GPIO_OUT);
	}
	delay_us(30000);
	step(r, "panel step 2: reset high 15 ms, low 50 ms, high 100 ms");
	pin_level(r, r->panel.pins[RGB_RESET], true);
	delay_us(15000);
	pin_level(r, r->panel.pins[RGB_RESET], false);
	delay_us(50000);
	pin_level(r, r->panel.pins[RGB_RESET], true);
	delay_us(100000);
	step(r, "panel step 3: send every init entry, then wait 50 ms");
	unsigned sent = rgb_init_send(&r->panel, serial_word, serial_delay, r);
	if (sent != r->panel.entries || r->lost) {
		return "the panel init list did not finish";
	}
	delay_us(50000);
	step(r, "check LCD0 line progress for up to three frames before enabling the output");
	uint32_t first, last;
	bool running = scan_progress(&r->panel.mode, &first, &last);
	if (r->verbose) {
		printf("pieboot: H700 LCD: line %u to %u; timing 0x%08x 0x%08x 0x%08x, polarity 0x%08x\n", first, last,
		    reg_read(TCON_BASE + TCON_HORIZONTAL), reg_read(TCON_BASE + TCON_VERTICAL),
		    reg_read(TCON_BASE + TCON_SYNC), reg_read(TCON_BASE + TCON_POLARITY));
	}
	if (!running) {
		return "LCD0 line counter did not advance within three frames";
	}
	step(r, "panel step 4: enable LCD0 output, then wait 100 ms");
	change(r, TCON_TOP_BASE + TOP_CONTROL, TOP_LCD0_GPIO_DISABLE, 0);
	set_reg(r, TCON_BASE + TCON_TRISTATE, 0);
	delay_us(100000);
	step(r, "panel step 5: PWM0 at 50000 Hz and 50 percent duty, then PD28 to pwm0");
	return backlight_on(r);
}

static struct fdt_node *
framebuffer_parent(const struct fdt *fdt)
{
	struct fdt_node *n = fdt_path(fdt, "/chosen");
	unsigned ac = fdt_address_cells(n), sc = fdt_size_cells(n);
	return n && ac >= 1 && ac <= 2 && sc >= 1 && sc <= 2 ? n : NULL;
}

static void
framebuffer_node(struct fdt_node *parent, uint64_t framebuffer, const struct dsi_mode *mode)
{
	uint64_t values[] = { framebuffer, (uint64_t)mode->hdisplay * mode->vdisplay * 4 };
	uint8_t cells[16];
	unsigned offset = 0;
	for (unsigned i = 0; i < 2; i++) {
		unsigned n = i ? fdt_size_cells(parent) : fdt_address_cells(parent);
		for (unsigned c = n; c > 0; c--) {
			uint32_t value = (uint32_t)(values[i] >> (32 * (c - 1)));
			cells[offset++] = (uint8_t)(value >> 24);
			cells[offset++] = (uint8_t)(value >> 16);
			cells[offset++] = (uint8_t)(value >> 8);
			cells[offset++] = (uint8_t)value;
		}
	}
	char name[40];
	snprintf(name, sizeof(name), "framebuffer@%lx", framebuffer);
	struct fdt_node *node = fdt_add_node(parent, name);
	static const char compatible[] = "simple-framebuffer", format[] = "x8r8g8b8", status[] = "okay";
	fdt_add_prop(node, "compatible", compatible, sizeof(compatible));
	fdt_add_prop(node, "reg", cells, offset);
	fdt_add_prop_u32(node, "width", mode->hdisplay);
	fdt_add_prop_u32(node, "height", mode->vdisplay);
	fdt_add_prop_u32(node, "stride", (uint32_t)mode->hdisplay * 4);
	fdt_add_prop(node, "format", format, sizeof(format));
	fdt_add_prop(node, "status", status, sizeof(status));
}

#define MODE_RECORD_VERSION             1u
#define MODE_RECORD_WORDS               22u
#define MODE_RECORD_PANEL               64u
#define MODE_RECORD_HSYNC_HIGH          1u
#define MODE_RECORD_VSYNC_HIGH          2u
#define MODE_RECORD_RGB666              4u
#define FORMAT_XRGB8888                 0x34325258u

static void
mode_record(struct fdt_node *chosen, const struct rgb_panel *panel, uint64_t framebuffer)
{
	const struct dsi_mode *m = &panel->mode;
	uint32_t stride = (uint32_t)m->hdisplay * 4;
	uint32_t words[MODE_RECORD_WORDS] = {
		MODE_RECORD_VERSION, MODE_RECORD_WORDS * 4 + MODE_RECORD_PANEL, 0, 0, DE33_UI_CHANNEL, 0,
		(uint32_t)framebuffer, (uint32_t)(framebuffer >> 32), stride * m->vdisplay, stride, FORMAT_XRGB8888,
		m->clock_khz, m->hdisplay, m->hsync_start, m->hsync_end, m->htotal,
		m->vdisplay, m->vsync_start, m->vsync_end, m->vtotal,
		(m->hsync_low ? 0 : MODE_RECORD_HSYNC_HIGH) | (m->vsync_low ? 0 : MODE_RECORD_VSYNC_HIGH) |
		    (panel->rgb666 ? MODE_RECORD_RGB666 : 0),
		panel->phase * 90,
	};
	uint8_t record[MODE_RECORD_WORDS * 4 + MODE_RECORD_PANEL];
	memset(record, 0, sizeof(record));
	for (unsigned i = 0; i < MODE_RECORD_WORDS; i++) {
		for (unsigned b = 0; b < 4; b++) {
			record[4 * i + b] = (uint8_t)(words[i] >> (8 * b));
		}
	}
	size_t name = panel->name ? strlen(panel->name) : 0;
	if (name < MODE_RECORD_PANEL) {
		memcpy(record + MODE_RECORD_WORDS * 4, panel->name, name);
	}
	fdt_add_prop(chosen, "pieboot,display-mode", record, sizeof(record));
}

bool
sun_display_board(const struct fdt *fdt)
{
	struct fdt_node *node = fdt_path(fdt, "/panel");
	return fdt_is_compatible(fdt->root, "allwinner,sun50i-h700") && rgb_node_enabled(node) &&
	    fdt_is_compatible(node, "pie,spi9-rgb-panel");
}

static bool
panel_opt(const char *opts, const char *name)
{
	size_t n = strlen(name);
	for (const char *p = opts; p && *p;) {
		const char *end = strchr(p, ',');
		size_t len = end ? (size_t)(end - p) : strlen(p);
		if (len == n && !memcmp(p, name, n)) {
			return true;
		}
		p = end ? end + 1 : NULL;
	}
	return false;
}

static void
test_wait(void)
{
	for (unsigned s = 0; s < 8; s++) {
		fallback_renew();
		delay_us(1000000);
	}
	fallback_renew();
}

static void
test_phases(uint64_t framebuffer, uint64_t bytes)
{
	uint64_t blend = DE_BASE + DE33_DISPLAY_OFFSET + BLENDER_OFFSET;
	uint32_t control = reg_read(TCON_BASE + TCON_LCD_CONTROL);
	printf("pieboot: H700 LCD: test 1: LCD0 colour check for 8 s\n");
	reg_write(TCON_BASE + TCON_LCD_CONTROL, (control & ~7u) | 1);
	test_wait();
	reg_write(TCON_BASE + TCON_LCD_CONTROL, control);
	printf("pieboot: H700 LCD: test 2: DE background red, pipes off, for 8 s\n");
	reg_write(blend + BLEND_BACKGROUND, 0xffff0000);
	reg_write(blend + BLEND_PIPES, 0);
	test_wait();
	reg_write(blend + BLEND_PIPES, (1u << 8) | 1);
	reg_write(blend + BLEND_BACKGROUND, 0xff000000);
	printf("pieboot: H700 LCD: test 3: framebuffer green for 8 s\n");
	volatile uint32_t *px = (volatile uint32_t *)(uintptr_t)framebuffer;
	for (uint64_t i = 0; i < bytes / 4; i++) {
		px[i] = 0xff00ff00;
	}
	dsb_sy();
	test_wait();
	memset((void *)(uintptr_t)framebuffer, 0, bytes);
	dsb_sy();
	printf("pieboot: H700 LCD: test 4: normal output\n");
}

bool
sun_display(struct fdt *fdt, const char *opts, bool verbose, struct place_range ram,
    const struct place_range *busy, unsigned nbusy, uint64_t *base, uint64_t *size)
{
	if (!sun_display_board(fdt) || fdt_find_compatible(fdt->root, "simple-framebuffer")) {
		return false;
	}
	if (panel_opt(opts, "off")) {
		printf("pieboot: H700 LCD: off, as pieboot.panel asks\n");
		return false;
	}
	struct sun_run run = { .verbose = verbose };
	struct fdt_node *panel = fdt_path(fdt, "/panel");
	const char *why = "no usable pie,panel-* node under /panel";
	bool parsed = false;
	for (struct fdt_node *entry = panel->child; entry; entry = entry->sibling) {
		if (strncmp(entry->name, "pie,panel-", 10) || !rgb_node_enabled(entry)) {
			continue;
		}
		if (rgb_panel_parse(fdt, entry, PIXEL_KHZ, &run.panel, &why)) {
			parsed = true;
			break;
		}
		printf("pieboot: H700 LCD: %s: %s; left out\n", entry->name, why);
	}
	if (!parsed) {
		printf("pieboot: H700 LCD: %s; panel left off\n", why);
		return false;
	}
	static const struct rgb_gpio pins[RGB_PINS] = {
		{ 8, 8, true }, { 8, 9, false }, { 8, 10, false }, { 8, 14, true }, { 8, 15, false },
	};
	for (unsigned i = 0; i < RGB_PINS; i++) {
		if (run.panel.pins[i].bank != pins[i].bank || run.panel.pins[i].pin != pins[i].pin ||
		    run.panel.pins[i].active_low != pins[i].active_low) {
			why = "GPIO wiring differs from the supported H700 panel";
		}
	}
	uint64_t bytes = ALIGN_UP((uint64_t)run.panel.mode.hdisplay * run.panel.mode.vdisplay * 4, 0x4000);
	bool room = ram.base < ram.end && ram.end - ram.base > bytes && !(ram.end & 0x3fff) &&
	    ram.end <= 0x100000000ull;
	uint64_t framebuffer = room ? ram.end - bytes : 0;
	for (unsigned i = 0; i < nbusy && room; i++) {
		room = busy[i].base >= busy[i].end || busy[i].end <= framebuffer || busy[i].base >= ram.end;
	}
	struct fdt_node *chosen = framebuffer_parent(fdt);
	if (!room) {
		why = "no clear framebuffer range below 4 GB at the top of RAM";
	} else if (!chosen) {
		why = "/chosen cannot take a framebuffer node";
	} else if (!read_cntfrq()) {
		why = "the timer frequency is zero";
	}
	if (!why) {
		step(&run, "check shared clock users and the IOMMU");
		why = clock_users();
	}
	if (!why) {
		why = panel_start(&run, framebuffer, bytes);
		if (why) {
			restore(&run);
		}
	}
	if (why) {
		printf("pieboot: H700 LCD: %s; panel left off\n", why);
		struct fdt_node *status = fdt_path(fdt, "/chosen");
		if (status) {
			fdt_add_prop(status, "pieboot,display", why, (uint32_t)strlen(why) + 1);
		}
		return false;
	}
	if (panel_opt(opts, "test")) {
		test_phases(framebuffer, bytes);
	}
	framebuffer_node(chosen, framebuffer, &run.panel.mode);
	mode_record(chosen, &run.panel, framebuffer);
	*base = framebuffer;
	*size = bytes;
	printf("pieboot: H700 LCD: %ux%u at %u kHz, %s; %u init entries; LCD0 running\n",
	    run.panel.mode.hdisplay, run.panel.mode.vdisplay, PIXEL_KHZ, run.panel.name, run.panel.entries);
	printf("pieboot: H700 LCD: framebuffer 0x%lx-0x%lx, PWM0 backlight at %u Hz and %u%% duty\n", framebuffer,
	    ram.end, BACKLIGHT_RATE_HZ, BACKLIGHT_DUTY_PERCENT);
	return true;
}
