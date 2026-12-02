#ifndef _BOARD_CONFIG_H_
#define _BOARD_CONFIG_H_

#include <driver/gpio.h>

#define AUDIO_INPUT_SAMPLE_RATE  16000
#define AUDIO_OUTPUT_SAMPLE_RATE 24000

// 强制 Simplex（麦克风和功放两组独立 I2S，共 6 根引脚）
#define AUDIO_I2S_METHOD_SIMPLEX

#ifdef AUDIO_I2S_METHOD_SIMPLEX

// ── 麦克风侧（MicroDeer 模块丝印 WS / SCK / SD）─────────────
#define AUDIO_I2S_MIC_GPIO_SCK  GPIO_NUM_4    // → 模块 SCK
#define AUDIO_I2S_MIC_GPIO_WS   GPIO_NUM_5    // → 模块 WS
#define AUDIO_I2S_MIC_GPIO_DIN  GPIO_NUM_6    // → 模块 SD

// ── 功放侧（MicroDeer 模块丝印 BCLK / LRCLK / DIN）────────
// ⚠️ GPIO18/19 = USB D-/D+ 物理数据线，绝对不能用（用了 USB 直接掉线）
//    GPIO20/21 = UART0 TX/RX（console），需在 sdkconfig 关掉 secondary
//    console 后让给 I2S（日志走 USB CDC 不受影响）
#define AUDIO_I2S_SPK_GPIO_BCLK GPIO_NUM_10   // → 模块 BCLK
#define AUDIO_I2S_SPK_GPIO_LRCK GPIO_NUM_20   // → 模块 LRCLK（需关 UART console）
#define AUDIO_I2S_SPK_GPIO_DOUT GPIO_NUM_21   // → 模块 DIN

#endif

// OLED SSD1306 0.96 寸 4 脚（I2C, 地址 0x3C）
//   接线定稿：SDA → GPIO9，SCL → GPIO8。
#define DISPLAY_SDA_PIN GPIO_NUM_9
#define DISPLAY_SCL_PIN GPIO_NUM_8
#define DISPLAY_WIDTH   128
#define DISPLAY_HEIGHT  64
#define DISPLAY_MIRROR_X true
#define DISPLAY_MIRROR_Y true

// 板载 BOOT 按键：靠板载上拉保持高，按下接地 → 低电平有效（active_low）
//   单击 = 唤醒 / 打断 / 关闭聆听；双击 = 切换文字/表情界面；开机按住 = 配网
#define BOOT_BUTTON_GPIO GPIO_NUM_0

// ── 改造后引脚占用一览（已去掉 4 路电机）─────────────────────
//   麦克风   : GPIO 4, 5, 6
//   功放     : GPIO 10, 20, 21
//   OLED I2C : GPIO 8, 9
//   BOOT 按键: GPIO 0
//   空闲脚   : GPIO 1, 2, 3, 7（原电机脚，现已释放，可另作他用）
// 避开：GPIO 18, 19 (USB D-/D+，占用后 USB 掉线)

#endif // _BOARD_CONFIG_H_
