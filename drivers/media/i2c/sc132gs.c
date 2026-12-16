// SPDX-License-Identifier: GPL-2.0
/*
 * sc132gs driver
 *
 * Copyright (C) 2017 Fuzhou Rockchip Electronics Co., Ltd.
 * V0.1.0: MIPI is ok.
 * V0.0X01.0X02 fix mclk issue when probe multiple camera.
 * V0.0X01.0X03 add enum_frame_interval function.
 * V0.0X01.0X04 add quick stream on/off
 * V0.0X01.0X05 add function g_mbus_config
 * V0.0X01.0X06 add function reset gpio control
 * V0.0X01.0X07 add 2-lane mode as default
 * V0.0X01.0X08 honor CSI-2 lane count and support single-supply modules
 * V0.0X01.0X09 allow 600 Mbps per lane with a 24 MHz input clock
 * V0.0X01.0X0A respect XSHUTDN and I2C power-up timing
 * V0.0X01.0X0B set frame intervals through vertical blanking and report NO_HDR
 * V0.0X01.0X0C add opt-in RK3588 DC132 two-lane 120 fps timing
 * V0.0X01.0X0D enumerate 120 fps on dual-frequency DC132 endpoints
 * V0.0X01.0X0E support dual-frequency DC132 endpoints on RK3576
 */

#include <linux/clk.h>
#include <linux/device.h>
#include <linux/delay.h>
#include <linux/gcd.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_graph.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/sysfs.h>
#include <linux/slab.h>
#include <linux/version.h>
#include <linux/rk-camera-module.h>
#include <media/media-entity.h>
#include <media/v4l2-async.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-subdev.h>
#include <linux/pinctrl/consumer.h>

#define DRIVER_VERSION			KERNEL_VERSION(0, 0x01, 0x0e)
#ifndef V4L2_CID_DIGITAL_GAIN
#define V4L2_CID_DIGITAL_GAIN		V4L2_CID_GAIN
#endif

#define MIPI_FREQ_180M			180000000
#define MIPI_FREQ_300M			300000000
#define MIPI_FREQ_360M			360000000
#define MIPI_FREQ_600M			600000000

#define PIXEL_RATE_WITH_180M		(MIPI_FREQ_180M * 2 / 10 * 2)
#define PIXEL_RATE_WITH_300M		(MIPI_FREQ_300M * 2 / 10 * 2)
#define PIXEL_RATE_WITH_360M		(MIPI_FREQ_360M * 2 / 8 * 1)
#define PIXEL_RATE_WITH_600M		(MIPI_FREQ_600M * 2 / 10 * 2)

#define SC132GS_XVCLK_FREQ		24000000

#define CHIP_ID				0x0132
#define SC132GS_REG_CHIP_ID		0x3107

#define SC132GS_REG_CTRL_MODE		0x0100
#define SC132GS_MODE_SW_STANDBY		0x0
#define SC132GS_MODE_STREAMING		BIT(0)

#define SC132GS_REG_EXPOSURE		0x3e00
#define	SC132GS_EXPOSURE_MIN		1
#define	SC132GS_EXPOSURE_STEP		1
#define SC132GS_EXPOSURE_MARGIN		8
#define SC132GS_VTS_MAX			0xffff

#define SC132GS_REG_COARSE_AGAIN	0x3e08
#define SC132GS_REG_FINE_AGAIN		0x3e09
#define SC132GS_REG_COARSE_DGAIN	0x3e06
#define SC132GS_REG_FINE_DGAIN		0x3e07

#define	ANALOG_GAIN_MIN			0x20
#define	ANALOG_GAIN_MAX			0x6c80
#define	ANALOG_GAIN_STEP		1
#define	ANALOG_GAIN_DEFAULT		0x20

#define SC132GS_REG_TEST_PATTERN	0x4501
#define SC132GS_TEST_PATTERN_BIT_MASK	BIT(3)

#define SC132GS_REG_VTS			0x320e

#define SC132GS_FLIP_REG		0x3221
#define SC132GS_HFLIP_MASK		0x06
#define SC132GS_VFLIP_MASK		0x60

#define REG_NULL			0xFFFF

#define SC132GS_REG_VALUE_08BIT		1
#define SC132GS_REG_VALUE_16BIT		2
#define SC132GS_REG_VALUE_24BIT		3

#define SC132GS_NAME			"sc132gs"

#define OF_CAMERA_PINCTRL_STATE_DEFAULT	"rockchip,camera_default"
#define OF_CAMERA_PINCTRL_STATE_SLEEP	"rockchip,camera_sleep"

static const char * const sc132gs_supply_names[] = {
	"avdd",		/* Analog power */
	"dovdd",	/* Digital I/O power */
	"dvdd",		/* Digital core power */
};

#define SC132GS_NUM_SUPPLIES ARRAY_SIZE(sc132gs_supply_names)

enum {
	LINK_FREQ_180M_INDEX,
	LINK_FREQ_360M_INDEX,
	LINK_FREQ_300M_INDEX,
	LINK_FREQ_600M_INDEX,
};

struct regval {
	u16 addr;
	u8 val;
};

struct sc132gs_mode {
	u32 width;
	u32 height;
	u32 max_fps;
	u32 hts_def;
	u32 vts_def;
	u32 exp_def;
	u32 link_freq_index;
	u64 pixel_rate;
	const struct regval *reg_list;
	u32 lanes;
	u32 bus_fmt;
};

struct sc132gs {
	struct i2c_client	*client;
	struct clk		*xvclk;
	struct gpio_desc	*reset_gpio;
	struct gpio_desc	*pwdn_gpio;
	struct regulator_bulk_data supplies[SC132GS_NUM_SUPPLIES];
	unsigned int		num_supplies;
	struct pinctrl		*pinctrl;
	struct pinctrl_state	*pins_default;
	struct pinctrl_state	*pins_sleep;
	struct v4l2_subdev	subdev;
	struct media_pad	pad;
	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl	*exposure;
	struct v4l2_ctrl	*anal_gain;
	struct v4l2_ctrl	*digi_gain;
	struct v4l2_ctrl	*hblank;
	struct v4l2_ctrl	*vblank;
	struct v4l2_ctrl	*test_pattern;
	struct v4l2_ctrl	*pixel_rate;
	struct v4l2_ctrl	*link_freq;
	struct v4l2_ctrl	*h_flip;
	struct v4l2_ctrl	*v_flip;
	struct mutex		mutex;
	bool			streaming;
	bool			power_on;
	bool			has_fast_link;
	bool			dual_link;
	bool			timing_pending;
	const struct sc132gs_mode *modes;
	unsigned int		num_modes;
	const struct sc132gs_mode *cur_mode;
	u32			module_index;
	const char		*module_facing;
	const char		*module_name;
	const char		*len_name;
	u8			flip;
};

#define to_sc132gs(sd) container_of(sd, struct sc132gs, subdev)

/*
 * Xclk 24Mhz
 * Pclk 90Mhz
 * linelength 1696(0x06a0)
 * framelength 2122(0x084a)
 * grabwindow_width 1080
 * grabwindow_height 1280
 * mipi 1 lane
 * max_framerate 30fps
 * mipi_datarate per lane 720Mbps
 */
static const struct regval sc132gs_1lane_8bit_regs[] = {
	{0x0103, 0x01},
	{0x0100, 0x00},

	//PLL bypass
	{0x36e9, 0x80},
	{0x36f9, 0x80},

	{0x3018, 0x12},
	{0x3019, 0x0e},
	{0x301a, 0xb4},
	{0x3031, 0x08},
	{0x3032, 0x60},
	{0x3038, 0x44},
	{0x3207, 0x17},
	{0x320c, 0x06},
	{0x320d, 0xa0},
	{0x320e, 0x08},
	{0x320f, 0x4a},
	{0x3250, 0xcc},
	{0x3251, 0x02},
	{0x3252, 0x08},
	{0x3253, 0x45},
	{0x3254, 0x05},
	{0x3255, 0x3b},
	{0x3306, 0x78},
	{0x330a, 0x00},
	{0x330b, 0xc8},
	{0x330f, 0x24},
	{0x3314, 0x80},
	{0x3315, 0x40},
	{0x3317, 0xf0},
	{0x331f, 0x12},
	{0x3364, 0x00},
	{0x3385, 0x41},
	{0x3387, 0x41},
	{0x3389, 0x09},
	{0x33ab, 0x00},
	{0x33ac, 0x00},
	{0x33b1, 0x03},
	{0x33b2, 0x12},
	{0x33f8, 0x02},
	{0x33fa, 0x01},
	{0x3409, 0x08},
	{0x34f0, 0xc0},
	{0x34f1, 0x20},
	{0x34f2, 0x03},
	{0x3622, 0xf5},
	{0x3630, 0x5c},
	{0x3631, 0x80},
	{0x3632, 0xc8},
	{0x3633, 0x32},
	{0x3638, 0x2a},
	{0x3639, 0x07},
	{0x363b, 0x48},
	{0x363c, 0x83},
	{0x363d, 0x10},
	{0x36ea, 0x3a},
	{0x36fa, 0x25},
	{0x36fb, 0x05},
	{0x36fd, 0x04},
	{0x3900, 0x11},
	{0x3901, 0x05},
	{0x3902, 0xc5},
	{0x3904, 0x04},
	{0x3908, 0x91},
	{0x391e, 0x00},
	{0x3e01, 0x53},
	{0x3e02, 0xe0},
	{0x3e09, 0x20},
	{0x3e0e, 0xd2},
	{0x3e14, 0xb0},
	{0x3e1e, 0x7c},
	{0x3e26, 0x20},
	{0x4418, 0x38},
	{0x4503, 0x10},
	{0x4837, 0x14},
	{0x5000, 0x0e},
	{0x540c, 0x51},
	{0x550f, 0x38},
	{0x5780, 0x67},
	{0x5784, 0x10},
	{0x5785, 0x06},
	{0x5787, 0x02},
	{0x5788, 0x00},
	{0x5789, 0x00},
	{0x578a, 0x02},
	{0x578b, 0x00},
	{0x578c, 0x00},
	{0x5790, 0x00},
	{0x5791, 0x00},
	{0x5792, 0x00},
	{0x5793, 0x00},
	{0x5794, 0x00},
	{0x5795, 0x00},
	{0x5799, 0x04},

	{0x3037, 0x00},

	//PLL set
	{0x36e9, 0x24},
	{0x36f9, 0x24},

	{REG_NULL, 0x00},
};

/*
 * Xclk 24Mhz
 * Pclk 72Mhz
 * linelength 1500 (0x02ee * 2)
 * framelength 1400 (0x0578)
 * grabwindow_width 1080
 * grabwindow_height 1280
 * mipi 2 lane
 * max_framerate 30fps
 * mipi_datarate per lane 360Mbps
 */
static const struct regval sc132gs_2lane_10bit_regs[] = {
	{0x0103, 0x01},
	{0x0100, 0x00},

	//PLL bypass
	{0x36e9, 0x80},
	{0x36f9, 0x80},

	{0x3018, 0x32},
	{0x3019, 0x0c},
	{0x301a, 0xb4},
	{0x301f, 0x51},
	{0x3032, 0x60},
	{0x3038, 0x44},
	{0x3207, 0x17},
	{0x320c, 0x02},
	{0x320d, 0xee},
	{0x320e, 0x05},
	{0x320f, 0x78},
	{0x3250, 0xcc},
	{0x3251, 0x02},
	{0x3252, 0x05},
	{0x3253, 0x73},
	{0x3254, 0x05},
	{0x3255, 0x3b},
	{0x3306, 0x78},
	{0x330a, 0x00},
	{0x330b, 0xc8},
	{0x330f, 0x24},
	{0x3314, 0x80},
	{0x3315, 0x40},
	{0x3317, 0xf0},
	{0x331f, 0x12},
	{0x3364, 0x00},
	{0x3385, 0x41},
	{0x3387, 0x41},
	{0x3389, 0x09},
	{0x33ab, 0x00},
	{0x33ac, 0x00},
	{0x33b1, 0x03},
	{0x33b2, 0x12},
	{0x33f8, 0x02},
	{0x33fa, 0x01},
	{0x3409, 0x08},
	{0x34f0, 0xc0},
	{0x34f1, 0x20},
	{0x34f2, 0x03},
	{0x3622, 0xf5},
	{0x3630, 0x5c},
	{0x3631, 0x80},
	{0x3632, 0xc8},
	{0x3633, 0x32},
	{0x3638, 0x2a},
	{0x3639, 0x07},
	{0x363b, 0x48},
	{0x363c, 0x83},
	{0x363d, 0x10},
	{0x36ea, 0x36},
	{0x36eb, 0x04},
	{0x36ec, 0x13},
	{0x36ed, 0x24},
	{0x36fa, 0x2b},
	{0x36fb, 0x1b},
	{0x36fc, 0x11},
	{0x36fd, 0x34},
	{0x3900, 0x11},
	{0x3901, 0x05},
	{0x3902, 0xc5},
	{0x3904, 0x04},
	{0x3908, 0x91},
	{0x391e, 0x00},
	{0x3e01, 0x4e},
	{0x3e02, 0xc0},
	{0x3e09, 0x20},
	{0x3e0e, 0xd2},
	{0x3e14, 0xb0},
	{0x3e1e, 0x7c},
	{0x3e26, 0x20},
	{0x4418, 0x38},
	{0x4503, 0x10},
	{0x4837, 0x35},
	{0x5000, 0x0e},
	{0x540c, 0x51},
	{0x550f, 0x38},
	{0x5780, 0x67},
	{0x5784, 0x10},
	{0x5785, 0x06},
	{0x5787, 0x02},
	{0x5788, 0x00},
	{0x5789, 0x00},
	{0x578a, 0x02},
	{0x578b, 0x00},
	{0x578c, 0x00},
	{0x5790, 0x00},
	{0x5791, 0x00},
	{0x5792, 0x00},
	{0x5793, 0x00},
	{0x5794, 0x00},
	{0x5795, 0x00},
	{0x5799, 0x04},

	//flip
	//{0x3221, (0x3 << 5)},


	//PLL set
	{0x36e9, 0x54},
	{0x36f9, 0x50},

	//gain >= 2
	{0x33fa, 0x02},
	{0x3317, 0x14},

	{REG_NULL, 0x00},
};

/*
 * 24 MHz XCLK, 2 lanes, RAW10, 600 Mbps/lane. Based on the Rockchip
 * sequence above with timing values from the SC132GS 0x42 9k full-well
 * profile documented by Espressif (esp-video-components, 76da506371ee).
 * The stream handler applies exposure/gain before enabling the output.
 */
static const struct regval sc132gs_2lane_60fps_regs[] = {
	{0x0103, 0x01},
	{0x0100, 0x00},
	{0x36e9, 0x80},
	{0x36f9, 0x80},
	{0x3018, 0x32},
	{0x3019, 0x0c},
	{0x301a, 0xb4},
	{0x301f, 0x42},
	{0x3032, 0x20},
	{0x3038, 0x44},
	{0x3207, 0x17},
	{0x320c, 0x02},
	{0x320d, 0xee},
	{0x320e, 0x05},
	{0x320f, 0x78},
	{0x3221, 0x00},
	{0x3250, 0xcc},
	{0x3251, 0x02},
	{0x3252, 0x05},
	{0x3253, 0x73},
	{0x3254, 0x05},
	{0x3255, 0x3b},
	{0x3306, 0x78},
	{0x330a, 0x00},
	{0x330b, 0xc8},
	{0x330f, 0x24},
	{0x3314, 0x80},
	{0x3315, 0x40},
	{0x3317, 0xf0},
	{0x331f, 0x12},
	{0x3364, 0x00},
	{0x3385, 0x41},
	{0x3387, 0x41},
	{0x3389, 0x09},
	{0x33ab, 0x00},
	{0x33ac, 0x00},
	{0x33b1, 0x03},
	{0x33b2, 0x12},
	{0x33f8, 0x02},
	{0x33fa, 0x01},
	{0x3409, 0x08},
	{0x34f0, 0xc0},
	{0x34f1, 0x20},
	{0x34f2, 0x03},
	{0x3622, 0xf5},
	{0x3630, 0x5c},
	{0x3631, 0x80},
	{0x3632, 0xc8},
	{0x3633, 0x32},
	{0x3638, 0x2a},
	{0x3639, 0x07},
	{0x363b, 0x48},
	{0x363c, 0x83},
	{0x363d, 0x10},
	{0x36ea, 0x36},
	{0x36eb, 0x04},
	{0x36ec, 0x03},
	{0x36ed, 0x24},
	{0x36fa, 0x2b},
	{0x36fb, 0x0b},
	{0x36fc, 0x01},
	{0x36fd, 0x34},
	{0x3900, 0x11},
	{0x3901, 0x05},
	{0x3902, 0xc5},
	{0x3904, 0x04},
	{0x3908, 0x91},
	{0x391e, 0x00},
	{0x3e00, 0x00},
	{0x3e01, 0x57},
	{0x3e02, 0x00},
	{0x3e03, 0x0b},
	{0x3e08, 0x03},
	{0x3e09, 0x30},
	{0x3e0e, 0xd2},
	{0x3e14, 0xb0},
	{0x3e1e, 0x7c},
	{0x3e26, 0x20},
	{0x4418, 0x38},
	{0x4503, 0x10},
	{0x4800, 0x24},
	{0x4837, 0x1a},
	{0x5000, 0x0e},
	{0x540c, 0x51},
	{0x550f, 0x38},
	{0x5780, 0x67},
	{0x5784, 0x10},
	{0x5785, 0x06},
	{0x5787, 0x02},
	{0x5788, 0x00},
	{0x5789, 0x00},
	{0x578a, 0x02},
	{0x578b, 0x00},
	{0x578c, 0x00},
	{0x5790, 0x00},
	{0x5791, 0x00},
	{0x5792, 0x00},
	{0x5793, 0x00},
	{0x5794, 0x00},
	{0x5795, 0x00},
	{0x5799, 0x04},
	{0x36e9, 0x54},
	{0x36f9, 0x50},
	{0x33fa, 0x02},
	{0x3317, 0x14},
	{REG_NULL, 0x00},
};

/*
 * 24 MHz, two-lane RAW10 linear profile for the ArmSoM DC132.
 * Adapted from canmv-k230/mpp c3ad55181e19 (sensor_reg_table.c),
 * with explicit reset, output size and exposure MSB from the K230 Dart
 * SC132GS driver (hyperle/k230_rtos_sdk 016b86f38540). Keep the original
 * two-lane 0x3018/0x3019 settings. Validated on SiGE7 CAM0.
 */
/*
 * Copyright (c) 2023, Canaan Bright Sight Co., Ltd
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 * 1. Redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND
 * CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES,
 * INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 * SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
 * WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
 * NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */
static const struct regval sc132gs_2lane_120fps_regs[] = {
	{0x0103, 0x01},
	{0x0100, 0x00},
	{0x36e9, 0x80},
	{0x36f9, 0x80},
	{0x3018, 0x32},
	{0x3019, 0x0c},
	{0x301a, 0xb4},
	{0x301f, 0x3c},
	{0x3032, 0x60},
	{0x3038, 0x44},
	{0x3207, 0x17},
	{0x3208, 0x04},
	{0x3209, 0x38},
	{0x320a, 0x05},
	{0x320b, 0x00},
	{0x320c, 0x02},
	{0x320d, 0xee},
	{0x320e, 0x05},
	{0x320f, 0x46},
	{0x3250, 0xcc},
	{0x3251, 0x02},
	{0x3252, 0x05},
	{0x3253, 0x41},
	{0x3254, 0x05},
	{0x3255, 0x3b},
	{0x3306, 0x78},
	{0x330a, 0x00},
	{0x330b, 0xc8},
	{0x330f, 0x24},
	{0x3314, 0x80},
	{0x3315, 0x40},
	{0x3317, 0xf0},
	{0x331f, 0x12},
	{0x3364, 0x00},
	{0x3385, 0x41},
	{0x3387, 0x41},
	{0x3389, 0x09},
	{0x33ab, 0x00},
	{0x33ac, 0x00},
	{0x33b1, 0x03},
	{0x33b2, 0x12},
	{0x33f8, 0x02},
	{0x33fa, 0x01},
	{0x3409, 0x08},
	{0x34f0, 0xc0},
	{0x34f1, 0x20},
	{0x34f2, 0x03},
	{0x3622, 0xf5},
	{0x3630, 0x5c},
	{0x3631, 0x80},
	{0x3632, 0xc8},
	{0x3633, 0x32},
	{0x3638, 0x2a},
	{0x3639, 0x07},
	{0x363b, 0x48},
	{0x363c, 0x83},
	{0x363d, 0x10},
	{0x36ea, 0x36},
	{0x36eb, 0x04},
	{0x36ec, 0x03},
	{0x36ed, 0x24},
	{0x36fa, 0xe5},
	{0x36fb, 0x05},
	{0x36fc, 0x00},
	{0x36fd, 0x04},
	{0x3900, 0x11},
	{0x3901, 0x05},
	{0x3902, 0xc5},
	{0x3904, 0x04},
	{0x3908, 0x91},
	{0x391e, 0x00},
	{0x3e00, 0x00},
	{0x3e01, 0x53},
	{0x3e02, 0xe0},
	{0x3e09, 0x20},
	{0x3e0e, 0xd2},
	{0x3e14, 0xb0},
	{0x3e1e, 0x7c},
	{0x3e26, 0x20},
	{0x4418, 0x38},
	{0x4503, 0x10},
	{0x4837, 0x0d},
	{0x5000, 0x0e},
	{0x540c, 0x51},
	{0x550f, 0x38},
	{0x5780, 0x67},
	{0x5784, 0x10},
	{0x5785, 0x06},
	{0x5787, 0x02},
	{0x5788, 0x00},
	{0x5789, 0x00},
	{0x578a, 0x02},
	{0x578b, 0x00},
	{0x578c, 0x00},
	{0x5790, 0x00},
	{0x5791, 0x00},
	{0x5792, 0x00},
	{0x5793, 0x00},
	{0x5794, 0x00},
	{0x5795, 0x00},
	{0x5799, 0x04},
	{0x36e9, 0x24},
	{0x36f9, 0x51},
	{0x33fa, 0x01},
	{0x3317, 0xf0},
	{REG_NULL, 0x00},
};

static const struct sc132gs_mode sc132gs_120fps_mode = {
	.width = 1080,
	.height = 1280,
	.max_fps = 120,
	.exp_def = 0x053e,
	.hts_def = 0x02ee * 2,
	.vts_def = 0x0546,
	.link_freq_index = LINK_FREQ_600M_INDEX,
	.pixel_rate = PIXEL_RATE_WITH_600M,
	.reg_list = sc132gs_2lane_120fps_regs,
	.lanes = 2,
	.bus_fmt = MEDIA_BUS_FMT_SBGGR10_1X10,
};

static const struct sc132gs_mode sc132gs_60fps_mode = {
	.width = 1080,
	.height = 1280,
	.max_fps = 60,
	.exp_def = 0x0570,
	.hts_def = 0x02ee * 2,
	.vts_def = 0x0578,
	.link_freq_index = LINK_FREQ_300M_INDEX,
	.pixel_rate = PIXEL_RATE_WITH_300M,
	.reg_list = sc132gs_2lane_60fps_regs,
	.lanes = 2,
	.bus_fmt = MEDIA_BUS_FMT_SBGGR10_1X10,
};

static const struct sc132gs_mode supported_modes[] = {
	{
		.width = 1080,
		.height = 1280,
		.max_fps = 30,
		.exp_def = 0x04ec,
		.hts_def = 0x02ee * 2,
		.vts_def = 0x0578,
		.link_freq_index = LINK_FREQ_180M_INDEX,
		.pixel_rate      = PIXEL_RATE_WITH_180M,
		.reg_list = sc132gs_2lane_10bit_regs,
		.lanes    = 2,
		.bus_fmt  = MEDIA_BUS_FMT_SBGGR10_1X10,
	},

	{
		.width = 1080,
		.height = 1280,
		.max_fps = 30,
		.exp_def = 0x0148,
		.hts_def = 0x06a0,
		.vts_def = 0x084a,
		.link_freq_index = LINK_FREQ_360M_INDEX,
		.pixel_rate      = PIXEL_RATE_WITH_360M,
		.reg_list = sc132gs_1lane_8bit_regs,
		.lanes    = 1,
		.bus_fmt  = MEDIA_BUS_FMT_Y8_1X8,
	},
};

static const char * const sc132gs_test_pattern_menu[] = {
	"Disabled",
	"Vertical Color Bar Type 1",
	"Vertical Color Bar Type 2",
	"Vertical Color Bar Type 3",
	"Vertical Color Bar Type 4"
};

static const s64 link_freq_menu_items[] = {
	MIPI_FREQ_180M,
	MIPI_FREQ_360M,
	MIPI_FREQ_300M,
	MIPI_FREQ_600M,
};

/* Write registers up to 4 at a time */
static int sc132gs_write_reg(struct i2c_client *client,
	u16 reg, u32 len, u32 val)
{
	u32 buf_i, val_i;
	u8 buf[6];
	u8 *val_p;
	__be32 val_be;
	u32 ret;

	if (len > 4)
		return -EINVAL;

	buf[0] = reg >> 8;
	buf[1] = reg & 0xff;

	val_be = cpu_to_be32(val);
	val_p = (u8 *)&val_be;
	buf_i = 2;
	val_i = 4 - len;

	while (val_i < 4)
		buf[buf_i++] = val_p[val_i++];

	ret = i2c_master_send(client, buf, len + 2);
	if (ret != len + 2)
		return -EIO;

	return 0;
}

static int sc132gs_write_array(struct i2c_client *client,
	const struct regval *regs)
{
	u32 i;
	int ret = 0;

	for (i = 0; ret == 0 && regs[i].addr != REG_NULL; i++) {
		ret = sc132gs_write_reg(client, regs[i].addr,
					SC132GS_REG_VALUE_08BIT, regs[i].val);
		/* Let the sensor finish its software reset before writing the PLL. */
		if (!ret && regs[i].addr == 0x0103) {
			if (regs == sc132gs_2lane_120fps_regs)
				usleep_range(20000, 22000);
			else
				usleep_range(8000, 10000);
		}
	}

	return ret;
}

/* Read registers up to 4 at a time */
static int sc132gs_read_reg(struct i2c_client *client,
	u16 reg, unsigned int len, u32 *val)
{
	struct i2c_msg msgs[2];
	u8 *data_be_p;
	__be32 data_be = 0;
	__be16 reg_addr_be = cpu_to_be16(reg);
	int ret;

	if (len > 4 || !len)
		return -EINVAL;

	data_be_p = (u8 *)&data_be;
	/* Write register address */
	msgs[0].addr = client->addr;
	msgs[0].flags = 0;
	msgs[0].len = 2;
	msgs[0].buf = (u8 *)&reg_addr_be;

	/* Read data from register */
	msgs[1].addr = client->addr;
	msgs[1].flags = I2C_M_RD;
	msgs[1].len = len;
	msgs[1].buf = &data_be_p[4 - len];

	ret = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret != ARRAY_SIZE(msgs))
		return -EIO;

	*val = be32_to_cpu(data_be);

	return 0;
}

static int sc132gs_get_reso_dist(const struct sc132gs_mode *mode,
	struct v4l2_mbus_framefmt *framefmt)
{
	return abs(mode->width - framefmt->width) +
	       abs(mode->height - framefmt->height);
}

static const struct sc132gs_mode *
	sc132gs_find_best_fit(struct sc132gs *sc132gs, struct v4l2_subdev_format *fmt)
{
	struct v4l2_mbus_framefmt *framefmt = &fmt->format;
	int dist;
	int cur_best_fit = 0;
	int cur_best_fit_dist = -1;
	unsigned int i;

	for (i = 0; i < sc132gs->num_modes; i++) {
		dist = sc132gs_get_reso_dist(&sc132gs->modes[i], framefmt);
		if ((cur_best_fit_dist == -1 || dist < cur_best_fit_dist) &&
		    (sc132gs->modes[i].bus_fmt == framefmt->code)) {
			cur_best_fit_dist = dist;
			cur_best_fit = i;
		}
	}
	return &sc132gs->modes[cur_best_fit];
}

static int sc132gs_set_fmt(struct v4l2_subdev *sd,
			  struct v4l2_subdev_state *sd_state,
			  struct v4l2_subdev_format *fmt)
{
	struct sc132gs *sc132gs = to_sc132gs(sd);
	const struct sc132gs_mode *mode;
	s64 h_blank, vblank_def;

	mutex_lock(&sc132gs->mutex);

	/* Both DC132 links have the same format. S_FMT must not reset the PLL. */
	mode = sc132gs->has_fast_link ? sc132gs->cur_mode :
		sc132gs_find_best_fit(sc132gs, fmt);
	fmt->format.code = mode->bus_fmt;
	fmt->format.width = mode->width;
	fmt->format.height = mode->height;
	fmt->format.field = V4L2_FIELD_NONE;
	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY) {
#ifdef CONFIG_VIDEO_V4L2_SUBDEV_API
		*v4l2_subdev_get_try_format(sd, sd_state, fmt->pad) = fmt->format;
#else
		mutex_unlock(&sc132gs->mutex);
		return -ENOTTY;
#endif
	} else if (mode != sc132gs->cur_mode) {
		/* Re-applying the same format must preserve the frame interval. */
		if (sc132gs->streaming) {
			mutex_unlock(&sc132gs->mutex);
			return -EBUSY;
		}

		sc132gs->cur_mode = mode;
		h_blank = mode->hts_def - mode->width;
		__v4l2_ctrl_modify_range(sc132gs->hblank, h_blank,
					 h_blank, 1, h_blank);
		vblank_def = mode->vts_def - mode->height;
		__v4l2_ctrl_modify_range(sc132gs->vblank, vblank_def,
					 SC132GS_VTS_MAX - mode->height,
					 1, vblank_def);
		__v4l2_ctrl_s_ctrl_int64(sc132gs->pixel_rate, mode->pixel_rate);
		__v4l2_ctrl_s_ctrl(sc132gs->link_freq, mode->link_freq_index);
		__v4l2_ctrl_s_ctrl(sc132gs->vblank, vblank_def);
		__v4l2_ctrl_modify_range(sc132gs->exposure, SC132GS_EXPOSURE_MIN,
					 mode->vts_def - SC132GS_EXPOSURE_MARGIN,
					 SC132GS_EXPOSURE_STEP, mode->exp_def);
	}

	mutex_unlock(&sc132gs->mutex);

	return 0;
}

static int sc132gs_get_fmt(struct v4l2_subdev *sd,
			  struct v4l2_subdev_state *sd_state,
			  struct v4l2_subdev_format *fmt)
{
	struct sc132gs *sc132gs = to_sc132gs(sd);
	const struct sc132gs_mode *mode;

	mutex_lock(&sc132gs->mutex);
	mode = sc132gs->cur_mode;
	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY) {
#ifdef CONFIG_VIDEO_V4L2_SUBDEV_API
		fmt->format = *v4l2_subdev_get_try_format(sd, sd_state, fmt->pad);
#else
		mutex_unlock(&sc132gs->mutex);
		return -ENOTTY;
#endif
	} else {
		fmt->format.width = mode->width;
		fmt->format.height = mode->height;
		fmt->format.code = mode->bus_fmt;
		fmt->format.field = V4L2_FIELD_NONE;
	}
	mutex_unlock(&sc132gs->mutex);

	return 0;
}

static int sc132gs_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *sd_state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	struct sc132gs *sc132gs = to_sc132gs(sd);

	if (code->index >= sc132gs->num_modes)
		return -EINVAL;
	code->code = sc132gs->modes[code->index].bus_fmt;

	return 0;
}

static int sc132gs_enum_frame_sizes(struct v4l2_subdev *sd,
				   struct v4l2_subdev_state *sd_state,
				   struct v4l2_subdev_frame_size_enum *fse)
{
	struct sc132gs *sc132gs = to_sc132gs(sd);
	const struct sc132gs_mode *mode;
	unsigned int i, index = 0;

	for (i = 0; i < sc132gs->num_modes; i++) {
		mode = &sc132gs->modes[i];
		if (mode->bus_fmt != fse->code || index++ != fse->index)
			continue;

		fse->min_width = mode->width;
		fse->max_width = mode->width;
		fse->min_height = mode->height;
		fse->max_height = mode->height;
		return 0;
	}

	return -EINVAL;
}

static int sc132gs_enable_test_pattern(struct sc132gs *sc132gs, u32 pattern)
{
	u32 val = 0;
	int ret = 0;

	ret = sc132gs_read_reg(sc132gs->client, SC132GS_REG_TEST_PATTERN,
			       SC132GS_REG_VALUE_08BIT, &val);
	if (pattern)
		val |= SC132GS_TEST_PATTERN_BIT_MASK;
	else
		val &= ~SC132GS_TEST_PATTERN_BIT_MASK;

	ret |= sc132gs_write_reg(sc132gs->client, SC132GS_REG_TEST_PATTERN,
				SC132GS_REG_VALUE_08BIT, val);
	return ret;
}

static void sc132gs_get_module_inf(struct sc132gs *sc132gs,
				   struct rkmodule_inf *inf)
{
	memset(inf, 0, sizeof(*inf));
	strscpy(inf->base.sensor, SC132GS_NAME, sizeof(inf->base.sensor));
	strscpy(inf->base.module, sc132gs->module_name,
		sizeof(inf->base.module));
	strscpy(inf->base.lens, sc132gs->len_name, sizeof(inf->base.lens));
}

static long sc132gs_ioctl(struct v4l2_subdev *sd, unsigned int cmd, void *arg)
{
	struct sc132gs *sc132gs = to_sc132gs(sd);
	struct rkmodule_hdr_cfg *hdr = arg;
	long ret = 0;
	u32 stream = 0;

	switch (cmd) {
	case RKMODULE_GET_MODULE_INFO:
		sc132gs_get_module_inf(sc132gs, (struct rkmodule_inf *)arg);
		break;
	case RKMODULE_GET_HDR_CFG:
		memset(hdr, 0, sizeof(*hdr));
		hdr->hdr_mode = NO_HDR;
		hdr->esp.mode = HDR_NORMAL_VC;
		break;
	case RKMODULE_SET_HDR_CFG:
		/* Every register table is linear. Preserve the current VTS. */
		if (hdr->hdr_mode != NO_HDR)
			return -EINVAL;
		break;
	case RKMODULE_SET_QUICK_STREAM:
		stream = *((u32 *)arg);
		mutex_lock(&sc132gs->mutex);
		/* A quick restart cannot program a new PLL or reconfigure the PHY. */
		if (stream && sc132gs->has_fast_link && !sc132gs->streaming)
			ret = -EPIPE;
		else
			ret = sc132gs_write_reg(sc132gs->client, SC132GS_REG_CTRL_MODE,
						SC132GS_REG_VALUE_08BIT,
						stream ? SC132GS_MODE_STREAMING :
						SC132GS_MODE_SW_STANDBY);
		mutex_unlock(&sc132gs->mutex);
		break;
	default:
		ret = -ENOIOCTLCMD;
		break;
	}

	return ret;
}

#ifdef CONFIG_COMPAT
static long sc132gs_compat_ioctl32(struct v4l2_subdev *sd,
				   unsigned int cmd, unsigned long arg)
{
	void __user *up = compat_ptr(arg);
	struct rkmodule_inf *inf;
	struct rkmodule_hdr_cfg hdr;
	long ret = 0;
	u32 stream = 0;

	switch (cmd) {
	case RKMODULE_GET_MODULE_INFO:
		inf = kzalloc(sizeof(*inf), GFP_KERNEL);
		if (!inf) {
			ret = -ENOMEM;
			return ret;
		}

		ret = sc132gs_ioctl(sd, cmd, inf);
		if (!ret) {
			ret = copy_to_user(up, inf, sizeof(*inf));
			if (ret)
				ret = -EFAULT;
		}
		kfree(inf);
		break;
	case RKMODULE_GET_HDR_CFG:
		ret = sc132gs_ioctl(sd, cmd, &hdr);
		if (!ret && copy_to_user(up, &hdr, sizeof(hdr)))
			return -EFAULT;
		break;
	case RKMODULE_SET_HDR_CFG:
		if (copy_from_user(&hdr, up, sizeof(hdr)))
			return -EFAULT;
		ret = sc132gs_ioctl(sd, cmd, &hdr);
		break;
	case RKMODULE_SET_QUICK_STREAM:
		if (copy_from_user(&stream, up, sizeof(u32)))
			return -EFAULT;

		ret = sc132gs_ioctl(sd, cmd, &stream);
		break;
	default:
		ret = -ENOIOCTLCMD;
		break;
	}

	return ret;
}
#endif

static int sc132gs_set_ctrl_gain(struct sc132gs *sc132gs, u32 a_gain)
{
	int ret = 0;
	u32 fine_again_reg, coarse_again_reg, fine_dgain_reg, coarse_dgain_reg;

	if (a_gain < 0x20)
		a_gain = 0x20;
	if (a_gain > 0x6c80)
		a_gain = 0x6c80;

	if (a_gain < 0x3a) {/*1x~1.813*/
		fine_again_reg = a_gain;
		coarse_again_reg = 0x03;
		fine_dgain_reg = 0x80;
		coarse_dgain_reg = 0x00;
	} else if (a_gain < 0x74) {/*1.813~3.568x*/
		fine_again_reg = a_gain * 0x20 / 0x3a;
		coarse_again_reg = 0x23;
		fine_dgain_reg = 0x80;
		coarse_dgain_reg = 0x00;
	} else if (a_gain < 0xe8) { /*3.568x~7.250x*/
		fine_again_reg = a_gain * 0x20 / 0x74;
		coarse_again_reg = 0x27;
		fine_dgain_reg = 0x80;
		coarse_dgain_reg = 0x00;
	} else if (a_gain < 0x1d0) { /*7.250x~14.5x*/
		fine_again_reg = a_gain * 0x20 / 0xe8;
		coarse_again_reg = 0x2f;
		fine_dgain_reg = 0x80;
		coarse_dgain_reg = 0x00;
	} else if (a_gain < 0x3a0) { /*14.5x~28.547x*/
		fine_again_reg = a_gain * 0x20 / 0x1d0;
		coarse_again_reg = 0x3f;
		fine_dgain_reg = 0x80;
		coarse_dgain_reg = 0x00;
	} else if (a_gain < 0x740) { /*again:28.547x, dgain: 1x~2x*/
		fine_again_reg = 0x3f ;
		coarse_again_reg = 0x3f;
		fine_dgain_reg = a_gain * 0x8 / 0x3a;
		if(fine_dgain_reg < 0x80) fine_dgain_reg =0x80;
		else fine_dgain_reg = fine_dgain_reg & 0xfc;
		coarse_dgain_reg = 0x00;
	} else if (a_gain < 0xe80) { /*again:28.547x, dgain: 2x~4x*/
		fine_again_reg = 0x3f ;
		coarse_again_reg = 0x3f;
		fine_dgain_reg = a_gain * 0x8 / 0x74;
		if(fine_dgain_reg < 0x80) fine_dgain_reg =0x80;
		else fine_dgain_reg = fine_dgain_reg & 0xfc;
		coarse_dgain_reg = 0x01;
	} else if (a_gain < 0x1d00) { /*again:28.547x, dgain: 4x~8x*/
		fine_again_reg = 0x3f ;
		coarse_again_reg = 0x3f;
		fine_dgain_reg = a_gain * 0x8 / 0xe8;
		if(fine_dgain_reg < 0x80) fine_dgain_reg =0x80;
		else fine_dgain_reg = fine_dgain_reg & 0xfc;
		coarse_dgain_reg = 0x03;
	} else if (a_gain < 0x3a00) { /*again:28.547x, dgain: 8x~16x*/
		fine_again_reg = 0x3f ;
		coarse_again_reg = 0x3f;
		fine_dgain_reg = a_gain * 0x8 / 0x1d0;
		if(fine_dgain_reg < 0x80) fine_dgain_reg =0x80;
		else fine_dgain_reg = fine_dgain_reg & 0xfc;
		coarse_dgain_reg = 0x07;
	} else { /*again:28.547x, dgain: 16x~31.5x*/
		fine_again_reg = 0x3f ;
		coarse_again_reg = 0x3f;
		fine_dgain_reg = a_gain * 0x8 / 0x3a0;
		if(fine_dgain_reg < 0x80) fine_dgain_reg =0x80;
		else fine_dgain_reg = fine_dgain_reg & 0xfc;
		coarse_dgain_reg = 0x0f;
	}
	ret = sc132gs_write_reg(sc132gs->client,
		SC132GS_REG_COARSE_AGAIN,
		SC132GS_REG_VALUE_08BIT,
		coarse_again_reg);
	ret |= sc132gs_write_reg(sc132gs->client,
		SC132GS_REG_FINE_AGAIN,
		SC132GS_REG_VALUE_08BIT,
		fine_again_reg);
	ret |= sc132gs_write_reg(sc132gs->client,
		SC132GS_REG_COARSE_DGAIN,
		SC132GS_REG_VALUE_08BIT,
		coarse_dgain_reg);
	ret |= sc132gs_write_reg(sc132gs->client,
		SC132GS_REG_FINE_DGAIN,
		SC132GS_REG_VALUE_08BIT,
		fine_dgain_reg);
	if (a_gain < 0x40) {
		ret |= sc132gs_write_reg(sc132gs->client,
			0x33fa,
			SC132GS_REG_VALUE_08BIT,
			0x01);
		ret |= sc132gs_write_reg(sc132gs->client,
			0x3317,
			SC132GS_REG_VALUE_08BIT,
			0xf0);
	} else {
		ret |= sc132gs_write_reg(sc132gs->client,
			0x33fa,
			SC132GS_REG_VALUE_08BIT,
			0x02);
		ret |= sc132gs_write_reg(sc132gs->client,
			0x3317,
			SC132GS_REG_VALUE_08BIT,
			sc132gs->cur_mode == &sc132gs_120fps_mode ? 0x14 : 0x0a);
	}

	return ret;
}

/* Preserve reserved bits when configuring the Dart RAW10/free-run fields. */
static int sc132gs_prepare_fast_link(struct sc132gs *sc132gs)
{
	static const struct {
		u16 reg;
		u8 mask;
		u8 val;
	} fields[] = {
		{ 0x3031, 0x0f, 0x0a }, /* CSI-2 RAW10 */
		{ 0x3037, 0x60, 0x00 }, /* byte serializer */
		{ 0x3654, 0x08, 0x00 }, /* non-inverted clock */
		{ 0x3222, 0x02, 0x00 }, /* free run */
		{ 0x3e03, 0x0f, 0x0b }, /* manual exposure and gain */
	};
	struct i2c_client *client = sc132gs->client;
	unsigned int i;
	u32 val;
	int ret;

	usleep_range(20000, 22000);
	for (i = 0; i < ARRAY_SIZE(fields); i++) {
		ret = sc132gs_read_reg(client, fields[i].reg, 1, &val);
		if (ret)
			return ret;
		if ((val & fields[i].mask) == fields[i].val)
			continue;

		val = (val & ~fields[i].mask) | fields[i].val;
		ret = sc132gs_write_reg(client, fields[i].reg, 1, val);
		if (ret)
			return ret;
	}

	return 0;
}

static int sc132gs_check_fast_link(struct sc132gs *sc132gs)
{
	const struct sc132gs_mode *mode = sc132gs->cur_mode;
	struct i2c_client *client = sc132gs->client;
	u32 width, height, vts, lanes, depth;
	int ret;

	ret = sc132gs_read_reg(client, 0x3208, 2, &width);
	if (ret)
		return ret;
	ret = sc132gs_read_reg(client, 0x320a, 2, &height);
	if (ret)
		return ret;
	ret = sc132gs_read_reg(client, SC132GS_REG_VTS, 2, &vts);
	if (ret)
		return ret;
	ret = sc132gs_read_reg(client, 0x3018, 1, &lanes);
	if (ret)
		return ret;
	ret = sc132gs_read_reg(client, 0x3031, 1, &depth);
	if (ret)
		return ret;

	lanes = (lanes >> 5) + 1;
	depth &= 0x0f;
	if (width != mode->width || height != mode->height ||
	    vts != mode->height + sc132gs->vblank->cur.val ||
	    lanes != mode->lanes || depth != 10) {
		dev_err(&client->dev, "unexpected readback: %ux%u VTS %u, %u lanes RAW%u\n",
			width, height, vts, lanes, depth);
		return -EIO;
	}

	return 0;
}

static int __sc132gs_start_stream(struct sc132gs *sc132gs)
{
	int ret;

	ret = sc132gs_write_array(sc132gs->client, sc132gs->cur_mode->reg_list);
	if (ret)
		return ret;

	if (sc132gs->cur_mode == &sc132gs_120fps_mode) {
		ret = sc132gs_prepare_fast_link(sc132gs);
		if (ret)
			return ret;
	}

	sc132gs->timing_pending = false;
	/* In case these controls are set before streaming */
	ret = __v4l2_ctrl_handler_setup(&sc132gs->ctrl_handler);
	if (ret)
		return ret;

	if (sc132gs->cur_mode == &sc132gs_120fps_mode) {
		ret = sc132gs_check_fast_link(sc132gs);
		if (ret)
			return ret;
	}

	return sc132gs_write_reg(sc132gs->client, SC132GS_REG_CTRL_MODE,
			SC132GS_REG_VALUE_08BIT, SC132GS_MODE_STREAMING);
}

static int __sc132gs_stop_stream(struct sc132gs *sc132gs)
{
	return sc132gs_write_reg(sc132gs->client, SC132GS_REG_CTRL_MODE,
			SC132GS_REG_VALUE_08BIT, SC132GS_MODE_SW_STANDBY);
}

/* VBLANK is the single source of timing state, including while suspended. */
static struct v4l2_fract sc132gs_frame_interval(struct sc132gs *sc132gs)
{
	const struct sc132gs_mode *mode = sc132gs->cur_mode;
	u32 lines_per_sec = mode->max_fps * mode->vts_def;
	u32 vts = mode->height + sc132gs->vblank->cur.val;
	u32 divisor = gcd(vts, lines_per_sec);

	return (struct v4l2_fract) {
		.numerator = vts / divisor,
		.denominator = lines_per_sec / divisor,
	};
}

static int sc132gs_s_stream(struct v4l2_subdev *sd, int on)
{
	struct sc132gs *sc132gs = to_sc132gs(sd);
	struct i2c_client *client = sc132gs->client;
	struct v4l2_fract interval;
	int ret = 0;

	mutex_lock(&sc132gs->mutex);
	on = !!on;
	if (on == sc132gs->streaming)
		goto unlock_and_return;

	interval = sc132gs_frame_interval(sc132gs);
	dev_info(&client->dev, "%s: on: %d, %ux%u@%u/%u fps\n", __func__, on,
		 sc132gs->cur_mode->width, sc132gs->cur_mode->height,
		 interval.denominator, interval.numerator);

	if (on) {
		ret = pm_runtime_get_sync(&client->dev);
		if (ret < 0) {
			pm_runtime_put_noidle(&client->dev);
			goto unlock_and_return;
		}

		ret = __sc132gs_start_stream(sc132gs);
		if (ret) {
			sc132gs->timing_pending = sc132gs->has_fast_link;
			v4l2_err(sd, "start stream failed while write regs\n");
			pm_runtime_put(&client->dev);
			goto unlock_and_return;
		}
	} else {
		__sc132gs_stop_stream(sc132gs);
		pm_runtime_put(&client->dev);
	}

	sc132gs->streaming = on;

unlock_and_return:
	mutex_unlock(&sc132gs->mutex);

	return ret;
}

static int sc132gs_s_power(struct v4l2_subdev *sd, int on)
{
	struct sc132gs *sc132gs = to_sc132gs(sd);
	struct i2c_client *client = sc132gs->client;
	int ret = 0;

	mutex_lock(&sc132gs->mutex);

	/* If the power state is not modified - no work to do. */
	if (sc132gs->power_on == !!on)
		goto unlock_and_return;

	if (on) {
		ret = pm_runtime_get_sync(&client->dev);
		if (ret < 0) {
			pm_runtime_put_noidle(&client->dev);
			goto unlock_and_return;
		}
		sc132gs->power_on = true;
	} else {
		pm_runtime_put(&client->dev);
		sc132gs->power_on = false;
	}

unlock_and_return:
	mutex_unlock(&sc132gs->mutex);

	return ret;
}

static int sc132gs_g_frame_interval(struct v4l2_subdev *sd,
				    struct v4l2_subdev_frame_interval *fi)
{
	struct sc132gs *sc132gs = to_sc132gs(sd);

	mutex_lock(&sc132gs->mutex);
	fi->interval = sc132gs_frame_interval(sc132gs);
	mutex_unlock(&sc132gs->mutex);

	return 0;
}

static int sc132gs_s_frame_interval(struct v4l2_subdev *sd,
				    struct v4l2_subdev_frame_interval *fi)
{
	struct sc132gs *sc132gs = to_sc132gs(sd);
	const struct sc132gs_mode *mode;
	u64 vts;
	int ret;

	if (fi->pad || !fi->interval.numerator || !fi->interval.denominator)
		return -EINVAL;

	mutex_lock(&sc132gs->mutex);
	/*
	 * An explicit 1/120 request also selects the fast link. Stay on that
	 * timebase for slower intervals until LINK_FREQ is explicitly restored.
	 */
	if (sc132gs->has_fast_link &&
	    fi->interval.denominator == 120ULL * fi->interval.numerator &&
	    sc132gs->cur_mode != &sc132gs_120fps_mode) {
		ret = __v4l2_ctrl_s_ctrl(sc132gs->link_freq, LINK_FREQ_600M_INDEX);
		if (ret)
			goto unlock;
	}

	mode = sc132gs->cur_mode;
	/* Keep the CSI-2 PLL running and round to the nearest whole line. */
	vts = (u64)mode->vts_def * mode->max_fps * fi->interval.numerator;
	vts = DIV_U64_ROUND_CLOSEST(vts, fi->interval.denominator);
	vts = clamp_t(u64, vts, mode->vts_def, SC132GS_VTS_MAX);
	ret = __v4l2_ctrl_s_ctrl(sc132gs->vblank, vts - mode->height);
	if (!ret)
		fi->interval = sc132gs_frame_interval(sc132gs);
unlock:
	mutex_unlock(&sc132gs->mutex);

	return ret;
}

static int __sc132gs_power_on(struct sc132gs *sc132gs)
{
	int ret;
	struct device *dev = &sc132gs->client->dev;

	if (!IS_ERR_OR_NULL(sc132gs->pins_default)) {
		ret = pinctrl_select_state(sc132gs->pinctrl,
					   sc132gs->pins_default);
		if (ret < 0)
			dev_err(dev, "could not set pins\n");
	}

	ret = clk_set_rate(sc132gs->xvclk, SC132GS_XVCLK_FREQ);
	if (ret < 0)
		dev_warn(dev, "Failed to set xvclk rate (24MHz)\n");
	if (clk_get_rate(sc132gs->xvclk) != SC132GS_XVCLK_FREQ)
		dev_warn(dev, "xvclk mismatched, modes are based on 24MHz\n");
	ret = clk_prepare_enable(sc132gs->xvclk);
	if (ret < 0) {
		dev_err(dev, "Failed to enable xvclk\n");
		return ret;
	}

	ret = regulator_bulk_enable(sc132gs->num_supplies, sc132gs->supplies);
	if (ret < 0) {
		dev_err(dev, "Failed to enable regulators\n");
		goto disable_clk;
	}

	if (sc132gs->reset_gpio)
		gpiod_set_value_cansleep(sc132gs->reset_gpio, 1);

	/* SC132GS v2.2, Fig. 1-2: allow AVDD to settle before XSHUTDN. */
	usleep_range(5000, 6000);

	if (sc132gs->pwdn_gpio)
		gpiod_set_value_cansleep(sc132gs->pwdn_gpio, 1);

	if (sc132gs->reset_gpio)
		gpiod_set_value_cansleep(sc132gs->reset_gpio, 0);

	/* T4 must exceed 2 ms before the first I2C transaction. */
	usleep_range(3000, 4000);

	return 0;

disable_clk:
	clk_disable_unprepare(sc132gs->xvclk);

	return ret;
}

static void __sc132gs_power_off(struct sc132gs *sc132gs)
{
	int ret;

	if (sc132gs->reset_gpio)
		gpiod_set_value_cansleep(sc132gs->reset_gpio, 1);

	if (sc132gs->pwdn_gpio)
		gpiod_set_value_cansleep(sc132gs->pwdn_gpio, 0);
	clk_disable_unprepare(sc132gs->xvclk);
	if (!IS_ERR_OR_NULL(sc132gs->pins_sleep)) {
		ret = pinctrl_select_state(sc132gs->pinctrl,
					   sc132gs->pins_sleep);
		if (ret < 0)
			dev_dbg(&sc132gs->client->dev, "could not set pins\n");
	}
	regulator_bulk_disable(sc132gs->num_supplies, sc132gs->supplies);
}

static int sc132gs_runtime_resume(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct sc132gs *sc132gs = to_sc132gs(sd);

	return __sc132gs_power_on(sc132gs);
}

static int sc132gs_runtime_suspend(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct sc132gs *sc132gs = to_sc132gs(sd);

	__sc132gs_power_off(sc132gs);

	return 0;
}

#ifdef CONFIG_VIDEO_V4L2_SUBDEV_API
static int sc132gs_open(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	struct sc132gs *sc132gs = to_sc132gs(sd);
	struct v4l2_mbus_framefmt *try_fmt =
				v4l2_subdev_get_try_format(sd, fh->state, 0);
	const struct sc132gs_mode *def_mode = &sc132gs->modes[0];

	mutex_lock(&sc132gs->mutex);
	/* Initialize try_fmt */
	try_fmt->width = def_mode->width;
	try_fmt->height = def_mode->height;
	try_fmt->code = def_mode->bus_fmt;
	try_fmt->field = V4L2_FIELD_NONE;

	mutex_unlock(&sc132gs->mutex);
	/* No crop or compose */

	return 0;
}
#endif

static int sc132gs_enum_frame_interval(struct v4l2_subdev *sd,
				      struct v4l2_subdev_state *sd_state,
				      struct v4l2_subdev_frame_interval_enum *fie)
{
	static const u32 dc132_fps[] = { 60, 30, 25, 15 };
	struct sc132gs *sc132gs = to_sc132gs(sd);
	unsigned int i, index = fie->index;

	/* RKCIF also enumerates with a zeroed format to size its DMA buffers. */
	for (i = 0; i < sc132gs->num_modes; i++) {
		const struct sc132gs_mode *mode = &sc132gs->modes[i];

		if ((fie->code && fie->code != mode->bus_fmt) ||
		    (fie->width && fie->width != mode->width) ||
		    (fie->height && fie->height != mode->height))
			continue;

		if (mode == &sc132gs_60fps_mode) {
			/* Preserve the four original indices on the default link. */
			if (READ_ONCE(sc132gs->cur_mode) == &sc132gs_120fps_mode) {
				if (index > ARRAY_SIZE(dc132_fps))
					return -EINVAL;
				fie->interval.denominator = index ? dc132_fps[index - 1] :
							    sc132gs_120fps_mode.max_fps;
			} else if (index < ARRAY_SIZE(dc132_fps)) {
				fie->interval.denominator = dc132_fps[index];
			} else if (sc132gs->dual_link && index == ARRAY_SIZE(dc132_fps)) {
				fie->interval.denominator = sc132gs_120fps_mode.max_fps;
			} else {
				return -EINVAL;
			}
		} else {
			/* Preserve the native interval on legacy endpoints. */
			if (index) {
				index--;
				continue;
			}
			fie->interval.denominator = mode->max_fps;
		}

		fie->code = mode->bus_fmt;
		fie->width = mode->width;
		fie->height = mode->height;
		fie->interval.numerator = 1;
		return 0;
	}

	return -EINVAL;
}

static int sc132gs_g_mbus_config(struct v4l2_subdev *sd, unsigned int pad_id,
				struct v4l2_mbus_config *config)
{
	struct sc132gs *sc132gs = to_sc132gs(sd);

	config->type = V4L2_MBUS_CSI2_DPHY;
	config->bus.mipi_csi2.num_data_lanes = sc132gs->cur_mode->lanes;

	return 0;
}

static const struct dev_pm_ops sc132gs_pm_ops = {
	SET_RUNTIME_PM_OPS(sc132gs_runtime_suspend,
			   sc132gs_runtime_resume, NULL)
};

#ifdef CONFIG_VIDEO_V4L2_SUBDEV_API
static const struct v4l2_subdev_internal_ops sc132gs_internal_ops = {
	.open = sc132gs_open,
};
#endif

static const struct v4l2_subdev_core_ops sc132gs_core_ops = {
	.s_power = sc132gs_s_power,
	.ioctl = sc132gs_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl32 = sc132gs_compat_ioctl32,
#endif
};

static const struct v4l2_subdev_video_ops sc132gs_video_ops = {
	.s_stream = sc132gs_s_stream,
	.g_frame_interval = sc132gs_g_frame_interval,
	.s_frame_interval = sc132gs_s_frame_interval,
};

static const struct v4l2_subdev_pad_ops sc132gs_pad_ops = {
	.enum_mbus_code = sc132gs_enum_mbus_code,
	.enum_frame_size = sc132gs_enum_frame_sizes,
	.enum_frame_interval = sc132gs_enum_frame_interval,
	.get_fmt = sc132gs_get_fmt,
	.set_fmt = sc132gs_set_fmt,
	.get_mbus_config = sc132gs_g_mbus_config,
};

static const struct v4l2_subdev_ops sc132gs_subdev_ops = {
	.core	= &sc132gs_core_ops,
	.video	= &sc132gs_video_ops,
	.pad	= &sc132gs_pad_ops,
};

static int sc132gs_set_vblank(struct sc132gs *sc132gs, u32 vblank)
{
	struct i2c_client *client = sc132gs->client;
	const struct sc132gs_mode *mode = sc132gs->cur_mode;
	u32 vts = mode->height + vblank;
	u32 exposure_max = vts - SC132GS_EXPOSURE_MARGIN;
	int ret;

	/* Shorten exposure before shortening the frame, even when streaming. */
	if (sc132gs->exposure->cur.val > exposure_max) {
		ret = __v4l2_ctrl_s_ctrl(sc132gs->exposure, exposure_max);
		if (ret)
			return ret;
	}

	if (!sc132gs->timing_pending && pm_runtime_get_if_in_use(&client->dev)) {
		ret = sc132gs_write_reg(client, SC132GS_REG_VTS,
					SC132GS_REG_VALUE_16BIT, vts);
		pm_runtime_put(&client->dev);
		if (ret)
			return ret;
	}

	return __v4l2_ctrl_modify_range(sc132gs->exposure, SC132GS_EXPOSURE_MIN,
					exposure_max, SC132GS_EXPOSURE_STEP,
					mode->exp_def);
}

/*
 * Set controls before the receiver reads LINK_FREQ. The sensor still has
 * the old PLL until the next full stream start, so only update the cache.
 */
static int sc132gs_set_timing(struct sc132gs *sc132gs,
			      const struct sc132gs_mode *mode, u32 vblank)
{
	u32 vblank_min = mode->vts_def - mode->height;
	int ret;

	WRITE_ONCE(sc132gs->cur_mode, mode);
	ret = __v4l2_ctrl_modify_range(sc132gs->vblank, vblank_min,
				       SC132GS_VTS_MAX - mode->height, 1, vblank_min);
	if (ret)
		return ret;
	ret = __v4l2_ctrl_s_ctrl(sc132gs->vblank, vblank);
	if (ret)
		return ret;
	/* A numerically unchanged VBLANK does not run its control callback. */
	ret = __v4l2_ctrl_modify_range(sc132gs->exposure, SC132GS_EXPOSURE_MIN,
				       mode->height + vblank - SC132GS_EXPOSURE_MARGIN,
				       SC132GS_EXPOSURE_STEP, mode->exp_def);
	if (ret)
		return ret;

	return __v4l2_ctrl_s_ctrl_int64(sc132gs->pixel_rate, mode->pixel_rate);
}

static int sc132gs_set_link_freq(struct sc132gs *sc132gs, int index)
{
	const struct sc132gs_mode *old = sc132gs->cur_mode;
	const struct sc132gs_mode *mode;
	u32 old_vblank = sc132gs->vblank->cur.val;
	u32 old_exposure = sc132gs->exposure->cur.val;
	bool was_pending = sc132gs->timing_pending;
	int ret;

	if (!sc132gs->has_fast_link)
		return -EINVAL;
	if (index == old->link_freq_index)
		return 0;
	if (sc132gs->streaming)
		return -EBUSY;

	switch (index) {
	case LINK_FREQ_300M_INDEX:
		mode = &sc132gs_60fps_mode;
		break;
	case LINK_FREQ_600M_INDEX:
		mode = &sc132gs_120fps_mode;
		break;
	default:
		return -EINVAL;
	}

	sc132gs->timing_pending = true;
	ret = sc132gs_set_timing(sc132gs, mode, mode->vts_def - mode->height);
	if (ret) {
		if (!sc132gs_set_timing(sc132gs, old, old_vblank) &&
		    !__v4l2_ctrl_s_ctrl(sc132gs->exposure, old_exposure))
			sc132gs->timing_pending = was_pending;
		else
			dev_err(&sc132gs->client->dev, "failed to restore sensor timing\n");
	}

	return ret;
}

static int sc132gs_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct sc132gs *sc132gs = container_of(ctrl->handler,
					       struct sc132gs, ctrl_handler);
	struct i2c_client *client = sc132gs->client;
	int ret = 0;

	if (ctrl->id == V4L2_CID_LINK_FREQ)
		return sc132gs_set_link_freq(sc132gs, ctrl->val);

	if (ctrl->id == V4L2_CID_VBLANK)
		return sc132gs_set_vblank(sc132gs, ctrl->val);

	if (sc132gs->timing_pending || !pm_runtime_get_if_in_use(&client->dev))
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE:
		/* 4 least significant bits of expsoure are fractional part */
		ret = sc132gs_write_reg(sc132gs->client, SC132GS_REG_EXPOSURE,
					SC132GS_REG_VALUE_24BIT, ctrl->val << 4);

		dev_dbg(&client->dev, "set exposure 0x%x \n",ctrl->val);
		break;
	case V4L2_CID_ANALOGUE_GAIN:
		ret = sc132gs_set_ctrl_gain(sc132gs, ctrl->val);
		dev_dbg(&client->dev, "set gain 0x%x \n",ctrl->val);
		break;
	case V4L2_CID_TEST_PATTERN:
		ret = sc132gs_enable_test_pattern(sc132gs, ctrl->val);
		break;
	case V4L2_CID_HFLIP:
		if (ctrl->val)
			sc132gs->flip |= SC132GS_HFLIP_MASK;
		else
			sc132gs->flip &= ~SC132GS_HFLIP_MASK;
		ret = sc132gs_write_reg(sc132gs->client, SC132GS_FLIP_REG,
					SC132GS_REG_VALUE_08BIT, sc132gs->flip);
		break;
	case V4L2_CID_VFLIP:
		if (ctrl->val)
			sc132gs->flip |= SC132GS_VFLIP_MASK;
		else
			sc132gs->flip &= ~SC132GS_VFLIP_MASK;

		ret = sc132gs_write_reg(sc132gs->client, SC132GS_FLIP_REG,
					SC132GS_REG_VALUE_08BIT, sc132gs->flip);
		break;
	default:
		dev_warn(&client->dev, "%s Unhandled id:0x%x, val:0x%x\n",
			 __func__, ctrl->id, ctrl->val);
		break;
	}

	pm_runtime_put(&client->dev);

	return ret;
}

static const struct v4l2_ctrl_ops sc132gs_ctrl_ops = {
	.s_ctrl = sc132gs_set_ctrl,
};

static int sc132gs_initialize_controls(struct sc132gs *sc132gs)
{
	const struct sc132gs_mode *mode;
	struct v4l2_ctrl_handler *handler;
	s64 exposure_max, vblank_def;
	u32 link_max = LINK_FREQ_300M_INDEX;
	u32 pixel_max = PIXEL_RATE_WITH_300M;
	const struct v4l2_ctrl_ops *link_ops = NULL;
	u32 h_blank;
	int ret;

	handler = &sc132gs->ctrl_handler;
	mode = sc132gs->cur_mode;
	ret = v4l2_ctrl_handler_init(handler, 8);
	if (ret)
		return ret;
	handler->lock = &sc132gs->mutex;

	if (sc132gs->has_fast_link) {
		link_max = LINK_FREQ_600M_INDEX;
		pixel_max = PIXEL_RATE_WITH_600M;
		link_ops = &sc132gs_ctrl_ops;
	}

	sc132gs->link_freq = v4l2_ctrl_new_int_menu(handler, link_ops, V4L2_CID_LINK_FREQ,
						    link_max, mode->link_freq_index,
						    link_freq_menu_items);
	if (sc132gs->link_freq) {
		if (sc132gs->has_fast_link)
			sc132gs->link_freq->menu_skip_mask = BIT(LINK_FREQ_180M_INDEX) |
							     BIT(LINK_FREQ_360M_INDEX);
		else
			sc132gs->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	}

	sc132gs->pixel_rate = v4l2_ctrl_new_std(handler, NULL,
						V4L2_CID_PIXEL_RATE,
						0, pixel_max,
						1, mode->pixel_rate);

	h_blank = mode->hts_def - mode->width;
	sc132gs->hblank = v4l2_ctrl_new_std(handler, NULL, V4L2_CID_HBLANK,
				h_blank, h_blank, 1, h_blank);
	if (sc132gs->hblank)
		sc132gs->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	vblank_def = mode->vts_def - mode->height;
	sc132gs->vblank = v4l2_ctrl_new_std(handler, &sc132gs_ctrl_ops,
				V4L2_CID_VBLANK, vblank_def,
				SC132GS_VTS_MAX - mode->height,
				1, vblank_def);

	exposure_max = mode->vts_def - SC132GS_EXPOSURE_MARGIN;
	sc132gs->exposure = v4l2_ctrl_new_std(handler, &sc132gs_ctrl_ops,
				V4L2_CID_EXPOSURE, SC132GS_EXPOSURE_MIN,
				exposure_max, SC132GS_EXPOSURE_STEP,
				mode->exp_def);

	sc132gs->anal_gain = v4l2_ctrl_new_std(handler, &sc132gs_ctrl_ops,
				V4L2_CID_ANALOGUE_GAIN, ANALOG_GAIN_MIN,
				ANALOG_GAIN_MAX, ANALOG_GAIN_STEP,
				ANALOG_GAIN_DEFAULT);

	sc132gs->test_pattern = v4l2_ctrl_new_std_menu_items(handler,
				&sc132gs_ctrl_ops, V4L2_CID_TEST_PATTERN,
				ARRAY_SIZE(sc132gs_test_pattern_menu) - 1,
				0, 0, sc132gs_test_pattern_menu);
	sc132gs->flip = 0;
	sc132gs->h_flip = v4l2_ctrl_new_std(handler, &sc132gs_ctrl_ops,
				V4L2_CID_HFLIP, 0, 1, 1, 0);

	sc132gs->v_flip = v4l2_ctrl_new_std(handler, &sc132gs_ctrl_ops,
				V4L2_CID_VFLIP, 0, 1, 1, 0);
	if (handler->error) {
		ret = handler->error;
		dev_err(&sc132gs->client->dev,
			"Failed to init controls(%d)\n", ret);
		goto err_free_handler;
	}
	sc132gs->subdev.ctrl_handler = handler;

	return 0;

err_free_handler:
	v4l2_ctrl_handler_free(handler);

	return ret;
}

static int sc132gs_check_sensor_id(struct sc132gs *sc132gs,
				  struct i2c_client *client)
{
	struct device *dev = &sc132gs->client->dev;
	u32 id = 0;
	int ret;

	ret = sc132gs_read_reg(client, SC132GS_REG_CHIP_ID,
			      SC132GS_REG_VALUE_16BIT, &id);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to read chip ID at 0x%02x\n",
				     client->addr);
	if (id != CHIP_ID) {
		dev_err(dev, "Unexpected sensor id(%04x)\n", id);
		return -ENODEV;
	}

	dev_info(dev, "Detected SC132GS CHIP ID = 0x%04x sensor\n", CHIP_ID);

	return 0;
}

static int sc132gs_configure_regulators(struct sc132gs *sc132gs)
{
	struct device *dev = &sc132gs->client->dev;
	unsigned int i;

	/* Modules with onboard regulators expose only their VCC input. */
	if (of_find_property(dev->of_node, "vcc-supply", NULL)) {
		sc132gs->num_supplies = 1;
		sc132gs->supplies[0].supply = "vcc";
	} else {
		sc132gs->num_supplies = SC132GS_NUM_SUPPLIES;
		for (i = 0; i < sc132gs->num_supplies; i++)
			sc132gs->supplies[i].supply = sc132gs_supply_names[i];
	}

	return devm_regulator_bulk_get(dev, sc132gs->num_supplies, sc132gs->supplies);
}

static int sc132gs_init_modes(struct sc132gs *sc132gs)
{
	struct device *dev = &sc132gs->client->dev;
	struct device_node *ep;
	unsigned int i;
	u64 freq[2] = {};
	int count = 0, lanes = 0;
	bool dc132, rk3588;

	ep = of_graph_get_next_endpoint(dev->of_node, NULL);
	if (ep) {
		lanes = of_property_count_u32_elems(ep, "data-lanes");
		if (of_find_property(ep, "link-frequencies", NULL)) {
			count = of_property_count_u64_elems(ep, "link-frequencies");
			if (count < 1 || count > 2 ||
			    of_property_read_u64_array(ep, "link-frequencies", freq, count)) {
				of_node_put(ep);
				return dev_err_probe(dev, -EINVAL, "Invalid link-frequencies\n");
			}
		}
		of_node_put(ep);
	}

	rk3588 = of_machine_is_compatible("rockchip,rk3588");
	dc132 = lanes == 2 &&
		!strcmp(sc132gs->module_name, "DC132-25MM-22P") &&
		!strcmp(sc132gs->len_name, "3464V1");
	if (count == 2) {
		if (!dc132 || (!rk3588 && !of_machine_is_compatible("rockchip,rk3576")) ||
		    min(freq[0], freq[1]) != MIPI_FREQ_300M ||
		    max(freq[0], freq[1]) != MIPI_FREQ_600M)
			return dev_err_probe(dev, -EINVAL, "Unsupported link frequency pair\n");
		sc132gs->dual_link = true;
	}

	/* Start at 60 fps regardless of the ordering of the two frequencies. */
	sc132gs->modes = supported_modes;
	sc132gs->num_modes = ARRAY_SIZE(supported_modes);
	if (lanes == 2 && (freq[0] == MIPI_FREQ_300M || sc132gs->dual_link)) {
		sc132gs->modes = &sc132gs_60fps_mode;
		sc132gs->num_modes = 1;
		/* Only legacy RK3588 overlays allow a fast link without declaring it. */
		sc132gs->has_fast_link = sc132gs->dual_link || (dc132 && rk3588);
	} else if (lanes > 0) {
		for (i = 0; i < ARRAY_SIZE(supported_modes); i++)
			if (supported_modes[i].lanes == lanes)
				break;
		if (i == ARRAY_SIZE(supported_modes))
			return dev_err_probe(dev, -EINVAL, "Unsupported lane count %d\n", lanes);

		sc132gs->modes = &supported_modes[i];
		if (freq[0] && freq[0] != link_freq_menu_items[sc132gs->modes->link_freq_index])
			return dev_err_probe(dev, -EINVAL, "Unsupported fixed link frequency\n");
		sc132gs->num_modes = 1;
	}

	sc132gs->cur_mode = &sc132gs->modes[0];
	return 0;
}

static int sc132gs_probe(struct i2c_client *client,
			const struct i2c_device_id *id)
{
	struct device *dev = &client->dev;
	struct device_node *node = dev->of_node;
	struct sc132gs *sc132gs;
	struct v4l2_subdev *sd;
	char facing[2];
	int ret;

	dev_info(dev, "driver version: %02x.%02x.%02x",
		DRIVER_VERSION >> 16,
		(DRIVER_VERSION & 0xff00) >> 8,
		DRIVER_VERSION & 0x00ff);

	sc132gs = devm_kzalloc(dev, sizeof(*sc132gs), GFP_KERNEL);
	if (!sc132gs)
		return -ENOMEM;

	ret = of_property_read_u32(node, RKMODULE_CAMERA_MODULE_INDEX,
				   &sc132gs->module_index);
	ret |= of_property_read_string(node, RKMODULE_CAMERA_MODULE_FACING,
				       &sc132gs->module_facing);
	ret |= of_property_read_string(node, RKMODULE_CAMERA_MODULE_NAME,
				       &sc132gs->module_name);
	ret |= of_property_read_string(node, RKMODULE_CAMERA_LENS_NAME,
				       &sc132gs->len_name);
	if (ret) {
		dev_err(dev, "could not get module information!\n");
		return -EINVAL;
	}
	sc132gs->client = client;
	ret = sc132gs_init_modes(sc132gs);
	if (ret)
		return ret;

	sc132gs->xvclk = devm_clk_get(dev, "xvclk");
	if (IS_ERR(sc132gs->xvclk))
		return dev_err_probe(dev, PTR_ERR(sc132gs->xvclk), "Failed to get xvclk\n");

	sc132gs->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(sc132gs->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(sc132gs->reset_gpio),
				     "Failed to get reset GPIO\n");

	sc132gs->pwdn_gpio = devm_gpiod_get_optional(dev, "pwdn", GPIOD_OUT_LOW);
	if (IS_ERR(sc132gs->pwdn_gpio))
		return dev_err_probe(dev, PTR_ERR(sc132gs->pwdn_gpio),
				     "Failed to get pwdn GPIO\n");

	ret = sc132gs_configure_regulators(sc132gs);
	if (ret) {
		dev_err(dev, "Failed to get power regulators\n");
		return ret;
	}

	/* A module with its own oscillator may not need any clock pins. */
	if (of_find_property(node, "pinctrl-names", NULL)) {
		sc132gs->pinctrl = devm_pinctrl_get(dev);
		if (IS_ERR(sc132gs->pinctrl))
			return dev_err_probe(dev, PTR_ERR(sc132gs->pinctrl),
					     "Failed to get pinctrl\n");


		sc132gs->pins_default =
			pinctrl_lookup_state(sc132gs->pinctrl,
					     OF_CAMERA_PINCTRL_STATE_DEFAULT);
		if (IS_ERR(sc132gs->pins_default))
			dev_dbg(dev, "could not get default pinstate\n");

		sc132gs->pins_sleep =
			pinctrl_lookup_state(sc132gs->pinctrl,
					     OF_CAMERA_PINCTRL_STATE_SLEEP);
		if (IS_ERR(sc132gs->pins_sleep))
			dev_dbg(dev, "could not get sleep pinstate\n");
	}
	mutex_init(&sc132gs->mutex);

	sd = &sc132gs->subdev;
	v4l2_i2c_subdev_init(sd, client, &sc132gs_subdev_ops);
	ret = sc132gs_initialize_controls(sc132gs);
	if (ret)
		goto err_destroy_mutex;

	ret = __sc132gs_power_on(sc132gs);
	if (ret)
		goto err_free_handler;

	ret = sc132gs_check_sensor_id(sc132gs, client);
	if (ret)
		goto err_power_off;

#ifdef CONFIG_VIDEO_V4L2_SUBDEV_API
	sd->internal_ops = &sc132gs_internal_ops;
	sd->flags |= V4L2_SUBDEV_FL_HAS_DEVNODE |
		     V4L2_SUBDEV_FL_HAS_EVENTS;
#endif
#if defined(CONFIG_MEDIA_CONTROLLER)
	sc132gs->pad.flags = MEDIA_PAD_FL_SOURCE;
	sd->entity.function = MEDIA_ENT_F_CAM_SENSOR;
	ret = media_entity_pads_init(&sd->entity, 1, &sc132gs->pad);
	if (ret < 0)
		goto err_power_off;
#endif

	memset(facing, 0, sizeof(facing));
	if (strcmp(sc132gs->module_facing, "back") == 0)
		facing[0] = 'b';
	else
		facing[0] = 'f';

	snprintf(sd->name, sizeof(sd->name), "m%02d_%s_%s %s",
		 sc132gs->module_index, facing,
		 SC132GS_NAME, dev_name(sd->dev));
	ret = v4l2_async_register_subdev_sensor(sd);
	if (ret) {
		dev_err(dev, "v4l2 async register subdev failed\n");
		goto err_clean_entity;
	}

	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);
	pm_runtime_idle(dev);

	return 0;

err_clean_entity:
#if defined(CONFIG_MEDIA_CONTROLLER)
	media_entity_cleanup(&sd->entity);
#endif
err_power_off:
	__sc132gs_power_off(sc132gs);
err_free_handler:
	v4l2_ctrl_handler_free(&sc132gs->ctrl_handler);
err_destroy_mutex:
	mutex_destroy(&sc132gs->mutex);

	return ret;
}

static void sc132gs_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct sc132gs *sc132gs = to_sc132gs(sd);

	v4l2_async_unregister_subdev(sd);
#if defined(CONFIG_MEDIA_CONTROLLER)
	media_entity_cleanup(&sd->entity);
#endif
	v4l2_ctrl_handler_free(&sc132gs->ctrl_handler);
	mutex_destroy(&sc132gs->mutex);

	pm_runtime_disable(&client->dev);
	if (!pm_runtime_status_suspended(&client->dev))
		__sc132gs_power_off(sc132gs);
	pm_runtime_set_suspended(&client->dev);
}

#if IS_ENABLED(CONFIG_OF)
static const struct of_device_id sc132gs_of_match[] = {
	{ .compatible = "smartsens,sc132gs" },
	{},
};
MODULE_DEVICE_TABLE(of, sc132gs_of_match);
#endif

static const struct i2c_device_id sc132gs_match_id[] = {
	{ "smartsens,sc132gs", 0 },
	{ },
};

static struct i2c_driver sc132gs_i2c_driver = {
	.driver = {
		.name = SC132GS_NAME,
		.pm = &sc132gs_pm_ops,
		.of_match_table = of_match_ptr(sc132gs_of_match),
	},
	.probe		= &sc132gs_probe,
	.remove		= &sc132gs_remove,
	.id_table	= sc132gs_match_id,
};

static int __init sensor_mod_init(void)
{
	return i2c_add_driver(&sc132gs_i2c_driver);
}

static void __exit sensor_mod_exit(void)
{
	i2c_del_driver(&sc132gs_i2c_driver);
}

device_initcall_sync(sensor_mod_init);
module_exit(sensor_mod_exit);

MODULE_DESCRIPTION("Smartsens sc132gs sensor driver");
MODULE_LICENSE("GPL v2");
