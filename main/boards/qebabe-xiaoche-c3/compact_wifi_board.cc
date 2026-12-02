// ESP32-C3-MINI1 「语音对话 + 表情」版固件
// ────────────────────────────────────────────────────────────────────────
// 保留:
//   · SSD1306 128×64 OLED（表情 / 状态文字 / 通知 / 屏幕自愈）
//   · I2S Simplex 录音 + 放音（数字麦 + 数字功放）
//   · 唤醒词、对话、打断、提示音
//   · WiFi 配网 / MQTT·WebSocket / OTA
//   · BOOT 按键（单击唤醒·打断 / 双击切文字·表情 / 开机按住配网）
//   · 网页服务（IP 查询、网页唤醒对话）
// 移除（本次改造）:
//   · Motor2WD 四路双 H 桥电机驱动（motor_controller.h 已删）
//   · VL53L0X 激光测距（vl53l0x_c3.cc/.h 已删）
//   · DistanceGuard 防碰撞 / 防跌落后台保护（distance_guard.cc/.h 已删）
//   · ExploreRunner 自动探索（随机溜达 + 避障）
//   · 7 个电机 / 测距类 MCP 语音工具
// ────────────────────────────────────────────────────────────────────────
#include "wifi_board.h"
#include "codecs/no_audio_codec.h"
#include "display/oled_display.h"
#include "system_reset.h"
#include "application.h"
#include "config.h"
#include "mcp_server.h"
#include "settings.h"
#include "web_server.h"
#include "boards/common/button.h"

#include <esp_log.h>
#include <esp_system.h>          // esp_reset_reason()
#include <esp_debug_helpers.h>   // esp_backtrace_print()
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <driver/i2c_master.h>
#include <driver/gpio.h>
#include <esp_rom_sys.h>         // esp_rom_delay_us
#include <exception>             // std::set_terminate
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_netif.h>           // self.network.get_ip
#include <cstdio>                // snprintf（IP 字符串）
#include <string>

#define TAG "C3Board"

class CompactWifiBoard : public WifiBoard {
private:
    Button boot_button_;                 // 板载 BOOT 按键（GPIO0：上拉 + 按下接地）
    bool boot_cfg_key_held_ = false;     // 开机瞬间 BOOT 是否按着 → 重新配网
    bool boot_click_to_consume_ = false; // 配网抬手那次"点击"要吃掉，别切成音频自测
    i2c_master_bus_handle_t display_i2c_bus_ = nullptr;
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    Display* display_ = nullptr;
    bool oled_recovery_started_ = false;   // 屏幕自愈任务只起一次
    int boot_line_state_ = -1;             // 建总线后 5ms 的原始 SDA/SCL 电平
int line_after_unstick_ = -1;          // 抖完 9 个时钟、总线还没建时的电平

    // ── I2C 总线初始化（OLED 独占，不再与测距模块共用）─────────────────
    void InitializeDisplayI2c() {
        // 上电时先抖开总线：上次断电/干扰可能让从机卡在半个字节里，
        //   它就一直拉着 SDA/SCL 等剩下的时钟 → 后面 probe 全 timeout。
        //   必须在 i2c_new_master_bus 之前做（那时引脚还是普通 GPIO）。
        UnstickI2cBusColdBoot();
        line_after_unstick_ = I2cLineState();   // 引脚已配上拉，这次读数有效
        i2c_master_bus_config_t bus_config = {};
        bus_config.i2c_port = (i2c_port_t)0;
        bus_config.sda_io_num = DISPLAY_SDA_PIN;
        bus_config.scl_io_num = DISPLAY_SCL_PIN;
        bus_config.clk_source = I2C_CLK_SRC_DEFAULT;
        bus_config.glitch_ignore_cnt = 7;
        bus_config.trans_queue_depth = 0;
        bus_config.flags.enable_internal_pullup = 1;
        ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &display_i2c_bus_));
        // 建总线后立刻采一次电平 —— 此刻一个事务都还没发生。
        //   若这时就 SCL=0 → 开机就被外部拉死（模块没供电 / 接线反 / 短地）；
        //   若这时是 1、运行中才变 0 → 是 I2C 外设自己卡住（另一类问题）。
vTaskDelay(pdMS_TO_TICKS(5));
        boot_line_state_ = I2cLineState();
        ESP_LOGW(TAG, "I2C idle lines after bus init: %s", LineStateText(boot_line_state_));
    }

    // ── 物理电平诊断（只读，绝不动 I2C 状态机）─────────────────────
    //   IDF 的 i2c 驱动用 GPIO 矩阵（PIN_FUNC_GPIO + gpio_input_enable +
    //   开漏输出）配置 SDA/SCL，所以 gpio_get_level() 读到的就是真实线电平。
    //   空闲时两根线必须都是 1（模块上拉 + 这里开的内部上拉 45k）。
    //   读到 0 只有两种可能，固件都救不了，别再调速率/时序：
    //     ① 线被短到 GND；② 某个从设备没供电 —— 未上电芯片的 ESD 保护
    //        二极管会把 SDA/SCL 钳在低电平，整条总线一起死。
    int I2cLineState() {   // bit1 = SDA, bit0 = SCL
        int sda = gpio_get_level((gpio_num_t)DISPLAY_SDA_PIN);
        int scl = gpio_get_level((gpio_num_t)DISPLAY_SCL_PIN);
        return (sda << 1) | scl;
    }

    static const char* LineStateText(int st) {
        if (st < 0) return "unknown";
        switch (st) {
            case 3:  return "SDA=1 SCL=1 (idle, ok)";
            case 1:  return "SDA=0 SCL=1 (SDA held low!)";
            case 2:  return "SDA=1 SCL=0 (SCL held low!)";
default: return "SDA=0 SCL=0 (both held low!!)";
        }
    }

    // ── 开机前解总线死锁：只用 GPIO 打 9 个 SCL，再补一个 STOP ──────────
    //   为什么不用 i2c_master_bus_reset()：见 InitializeSsd1306Display 里的警示，
    //   这个版本它会返回 ESP_ERR_INVALID_STATE 并把状态弄得更坏。
    //   死锁成因：从机（SSD1306）在半个字节中间被干扰打断，它就一直等剩下的
    //   时钟、把 SDA 拉低不放 → 主机后面每个事务都 timeout。
    // ⚠️⚠️ 只能在 i2c_new_master_bus() **之前**调用（此时引脚是自由 GPIO）。
    //   实测：运行期把引脚从 I2C 外设手里抢过来抖时钟 → 外设收到假边沿触发
    //   RX FIFO 中断，ISR 里拿着过期指针写数据 → Guru Meditation 后稳定重启。
    //   所以运行期【绝不】动引脚，宁可等用户插紧线。
    void UnstickI2cBusColdBoot() {
        const auto sda = (gpio_num_t)DISPLAY_SDA_PIN;
        const auto scl = (gpio_num_t)DISPLAY_SCL_PIN;
        gpio_config_t io = {};
        io.pin_bit_mask = (1ULL << (int)sda) | (1ULL << (int)scl);
        io.mode = GPIO_MODE_INPUT_OUTPUT_OD;
        io.pull_up_en = GPIO_PULLUP_ENABLE;
        io.pull_down_en = GPIO_PULLDOWN_DISABLE;
        io.intr_type = GPIO_INTR_DISABLE;
        gpio_config(&io);
        gpio_set_level(sda, 1);
gpio_set_level(scl, 1);
        esp_rom_delay_us(10);
        for (int i = 0; i < 9; ++i) {          // 9 个时钟把半个字节吐完
            gpio_set_level(scl, 0); esp_rom_delay_us(5);
            gpio_set_level(scl, 1); esp_rom_delay_us(5);
        }
        gpio_set_level(sda, 0); esp_rom_delay_us(5);   // 补一个 STOP：
        gpio_set_level(scl, 0); esp_rom_delay_us(5);   //   SCL 低 → 高 → SDA 低 → 高
        gpio_set_level(scl, 1); esp_rom_delay_us(5);
        gpio_set_level(sda, 1); esp_rom_delay_us(5);
    }

    // ── SSD1306 初始化 ────────────────────────────────────────────────
    void InitializeSsd1306Display() {
        // reflash 后 RTS 复位，OLED 自己还在内部上电复位里，
        //   这时候往 0x3C 写 init 命令会 NACK → panel_init 失败 → 走
        //   OledDisplay(nullptr,nullptr) 占位分支：渲染照跑、PushFrame 直接 return，
        //   **屏幕就永远停在上一次开机残留的画面上**。
        //   这里先等 OLED 上电稳定，再反复探测 0x3C，确认真在线才建 panel。
        vTaskDelay(pdMS_TO_TICKS(80));
        // ⚠️⚠️ 绝对不要在这里调 i2c_master_bus_reset()：
        //   它在"总线上已有设备"时返回 ESP_ERR_INVALID_STATE，但**已经把总线
//   状态弄坏**，之后连 probe 都 timeout。任何情况下都别再调这个 API。
        // 有些 SSD1306 模块的地址跳线是 0x3D，两个都探一下。
        uint8_t oled_addr = 0x3C;
        bool acked = false;
        // 实测这块屏上电到能 ACK 要接近 1 秒，所以给到 12 次 × 80ms ≈ 1s；
        //   再晚就交给后台自愈任务接管。
        for (int i = 0; i < 12 && !acked; ++i) {
            // 区分两种失败（这是判断"软件 or 硬件"的唯一依据）：
            //   ESP_ERR_NOT_FOUND = 从机回了 NACK  → 线是好的，只是该地址没设备
            //   ESP_ERR_TIMEOUT   = SCL 被拉住不放（>20ms）→ 总线物理卡死
            esp_err_t e3c = i2c_master_probe(display_i2c_bus_, 0x3C, 20);
            if (e3c == ESP_OK) {
                oled_addr = 0x3C; acked = true; break;
            }
            esp_err_t e3d = i2c_master_probe(display_i2c_bus_, 0x3D, 20);
            if (e3d == ESP_OK) {
                oled_addr = 0x3D; acked = true; break;
            }
            int lines = I2cLineState();
            ESP_LOGW(TAG, "OLED no ACK (attempt %d/12): 0x3C=%s 0x3D=%s | %s",
                     i + 1, esp_err_to_name(e3c), esp_err_to_name(e3d), LineStateText(lines));
if ((lines & 0x3) != 0x3) {
                // 线被钳在低电平 → 再探只是白等超时
                ESP_LOGE(TAG, "I2C 线被拉死在低电平！查 OLED 的 VCC/GND 是否真的接上"
                              "（模块不上电会把总线钳死）、SDA(GPIO%d)/SCL(GPIO%d) 是否短地",
                         (int)DISPLAY_SDA_PIN, (int)DISPLAY_SCL_PIN);
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(80));
        }
        if (acked) {
            ESP_LOGI(TAG, "OLED ACK ok at 0x%02X, creating panel", oled_addr);
        } else {
            // 探测不到也别急着放弃：可能是上拉/线长问题，仍然走正常流程试一次
            ESP_LOGE(TAG, "OLED still no ACK at 0x3C/0x3D after retries — will try anyway");
            ESP_LOGE(TAG, "  lines now: %s | after unstick: %s | after bus init: %s",
                     LineStateText(I2cLineState()), LineStateText(line_after_unstick_),
                     LineStateText(boot_line_state_));
        }

        esp_lcd_panel_io_i2c_config_t io_config = {};
        io_config.dev_addr = oled_addr;
        io_config.control_phase_bytes = 1;
io_config.dc_bit_offset = 6;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        // 100k：这块屏 + 现有杜邦线/内部上拉在 200k 下会偶发 NACK 和花屏
        //   （花屏 = 命令成功但数据部分失败，写到了错误的光标位置）。
        //   100k 下整帧 1024B ≈ 92ms，所以刷屏周期同时放宽到 250ms。
        io_config.scl_speed_hz = 100 * 1000;
        esp_err_t err = esp_lcd_new_panel_io_i2c_v2(display_i2c_bus_, &io_config, &panel_io_);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "panel_io create failed (%s), skip OLED", esp_err_to_name(err));
            return;
        }

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = -1;
        panel_config.bits_per_pixel = 1;
        esp_lcd_panel_ssd1306_config_t ssd1306_config = {
            .height = (uint8_t)DISPLAY_HEIGHT,
        };
        panel_config.vendor_config = &ssd1306_config;
        err = esp_lcd_new_panel_ssd1306(panel_io_, &panel_config, &panel_);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "ssd1306 create failed (%s), skip OLED", esp_err_to_name(err));
return;
        }

        // ⚠️ 关键：panel_init 会真的往 0x3C 写命令，无 OLED 时 I2C 无 ACK
        //    不能 ESP_ERROR_CHECK，否则 abort + 看门狗重启死循环
        err = esp_lcd_panel_init(panel_);
        // 第一次 NACK 不代表屏坏（上电时序 / 总线毛刺），再给两次机会
        for (int attempt = 0; err != ESP_OK && attempt < 2; ++attempt) {
            ESP_LOGW(TAG, "OLED panel_init retry %d (%s)", attempt + 1, esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(100));
            err = esp_lcd_panel_init(panel_);
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "OLED panel_init failed (%s) — no display on I2C bus. "
                          "降级为无显示模式（OledDisplay(nullptr, nullptr) 占位）",
                     esp_err_to_name(err));
            // 清理已分配的资源
            esp_lcd_panel_del(panel_);
            esp_lcd_panel_io_del(panel_io_);
            panel_ = nullptr;
            panel_io_ = nullptr;
            // ⚠️ **不要删 I2C 总线**：ESP32-C3 只有一个 I2C 控制器，删了重建不回来，
            //   而且后台自愈任务还要靠这条总线重探屏幕。
// 仍创建一个 OledDisplay(nullptr, nullptr) 占位 —— 这样 application.cc
            //   调 display->SetEmotion / SetStatus / ShowNotification 不会 segfault
            //   (OledDisplay 内部已支持 panel_=nullptr：PushFrame 立即返回，Lock 也判 nullptr)
            display_ = new OledDisplay(nullptr, nullptr,
                                       DISPLAY_WIDTH, DISPLAY_HEIGHT,
                                       DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
            // 后台每 5s 重探一次：线/供电恢复后自动接管，不用重启
            StartOledRecovery();
            return;
        }

        // ⚠️ 关键 bug 修复：esp_lcd_panel_ssd1306 的 init()（v5.5.x）只配置了
        //    charge pump / multiplex / COM pins，但**没有发 0xAF (DISP_ON)**！
        //    结果 RAM 写满了但屏幕一直黑屏。手动补一行打开显示。
        //    参数 true = DISP_ON；false = DISP_OFF（API 名字易混淆）
        esp_err_t on_ret = esp_lcd_panel_disp_on_off(panel_, true);
        if (on_ret != ESP_OK) {
            ESP_LOGW(TAG, "esp_lcd_panel_disp_on_off returned %s", esp_err_to_name(on_ret));
        }

        display_ = new OledDisplay(panel_io_, panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT,
DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
    }

    // 运行期重建面板（自愈用）：io + panel + init + DISP_ON，成功返回 true
    bool TryCreateOledPanel(uint8_t addr) {
        esp_lcd_panel_io_i2c_config_t io_config = {};
        io_config.dev_addr = addr;
        io_config.control_phase_bytes = 1;
        io_config.dc_bit_offset = 6;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        io_config.scl_speed_hz = 100 * 1000;
        if (esp_lcd_new_panel_io_i2c_v2(display_i2c_bus_, &io_config, &panel_io_) != ESP_OK) {
            panel_io_ = nullptr;
            return false;
        }
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = -1;
        panel_config.bits_per_pixel = 1;
        esp_lcd_panel_ssd1306_config_t ssd1306_config = {
            .height = (uint8_t)DISPLAY_HEIGHT,
        };
        panel_config.vendor_config = &ssd1306_config;
        if (esp_lcd_new_panel_ssd1306(panel_io_, &panel_config, &panel_) != ESP_OK) {
esp_lcd_panel_io_del(panel_io_);
            panel_io_ = nullptr;
            panel_ = nullptr;
            return false;
        }
        esp_err_t err = esp_lcd_panel_init(panel_);
        if (err != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(100));
            err = esp_lcd_panel_init(panel_);
        }
        if (err != ESP_OK) {
            esp_lcd_panel_del(panel_);
            esp_lcd_panel_io_del(panel_io_);
            panel_ = nullptr;
            panel_io_ = nullptr;
            return false;
        }
        esp_lcd_panel_disp_on_off(panel_, true);   // v5.5.x init 不发 DISP_ON
        return true;
    }

    // 屏幕自愈：开机时 OLED 不 ACK（接线/供电/上电时序）会导致整个会话都没显示。
    //   每 2s / 10s 重探 0x3C / 0x3D，一旦有 ACK 就重建面板并 AttachPanel 接管，
    //   用户重新插好线即可恢复，不用重启。
    void StartOledRecovery() {
        if (oled_recovery_started_) return;
        oled_recovery_started_ = true;
        xTaskCreate([](void* arg) {
            auto* self = static_cast<CompactWifiBoard*>(arg);
            // 前 60 秒每 2s 试一次（实测屏幕可能开机十几秒后才开始 ACK，
//   等太久用户会以为彻底坏了）；之后每 10s 一次，长期兜底。
            int fast_left = 30;
            for (;;) {
                vTaskDelay(pdMS_TO_TICKS(fast_left > 0 ? 2000 : 10000));
                if (fast_left > 0) fast_left--;
                if (self->display_i2c_bus_ == nullptr) continue;
                auto* od = static_cast<OledDisplay*>(self->display_);
                if (!od || !od->NeedsPanelRepair()) continue;   // 屏好好的就别动
                // 先摘掉渲染侧指针，再释放底层资源，避免推帧时用已释放句柄
                od->DetachPanel();
                if (self->panel_) { esp_lcd_panel_del(self->panel_); self->panel_ = nullptr; }
                if (self->panel_io_) { esp_lcd_panel_io_del(self->panel_io_); self->panel_io_ = nullptr; }
                // ⚠️ 这里不要再调 i2c_master_bus_reset：实测返回 ESP_ERR_INVALID_STATE
                // 总线被钳低时 probe 只会刷 "probe device timeout"，先读电平，
                //   不 OK 就静默跳过（30s 提示一次），别去打扰一根坏掉的总线。
                // ⚠️ 运行期【不要】去抖时钟救总线：会让外设收到假边沿 →
                //   ISR 拿过期指针写入 → Store access fault，十几秒一次重启。
int lines = self->I2cLineState();
                if ((lines & 0x3) != 0x3) {
                    static int64_t last_warn_ms = 0;
                    int64_t now_ms = esp_timer_get_time() / 1000;
                    if (now_ms - last_warn_ms > 30000) {
                        last_warn_ms = now_ms;
                        ESP_LOGW(TAG, "oled_recover: %s | after unstick: %s | after bus init: %s"
                                      " — 接线/供电问题，软件不再重试",
                                 LineStateText(lines),
                                 LineStateText(self->line_after_unstick_),
                                 LineStateText(self->boot_line_state_));
                    }
                    continue;
                }
                uint8_t addr = 0;
                if (i2c_master_probe(self->display_i2c_bus_, 0x3C, 10) == ESP_OK) addr = 0x3C;
                else if (i2c_master_probe(self->display_i2c_bus_, 0x3D, 10) == ESP_OK) addr = 0x3D;
                if (addr == 0) continue;
ESP_LOGW(TAG, "OLED responded at 0x%02X, rebuilding panel", addr);
                if (!self->TryCreateOledPanel(addr)) continue;
                od->AttachPanel(self->panel_io_, self->panel_);
            }
        }, "oled_recover", 3072, this, 2, nullptr);
    }

    // 开机那一刻按着 BOOT（GPIO0 低）= 要求重新配网。
    //   ⚠️ 连采 8 次滤上电抖动；GPIO0 不是 C3 的 strapping 脚（C3 是 2/8/9），
    //      所以按住开机不会进 ROM 下载模式，可以安全拿来当"配网键"。
    static bool SampleBootKeyAtPowerOn() {
        // ⚠️ 不要重新 gpio_config()：boot_button_ 的构造函数（成员初始化列表，
        //   早于本函数执行）已经把 GPIO0 配成输入并交给 iot_button 管理。
        //   再配一次（intr_type=DISABLE）会把它的中断关掉 → 按键整个失效。
        int low = 0;
        for (int i = 0; i < 8; ++i) {
            if (gpio_get_level(BOOT_BUTTON_GPIO) == 0) ++low;
            esp_rom_delay_us(2000);
        }
        return low >= 7;
    }

    // 板载 BOOT 按键：一个键走完「唤醒 / 打断 / 回时钟」
    //   空闲（时钟界面） → 按下 = 唤醒，开始聆听
    //   说话中           → 按下 = 打断（AbortSpeaking，服务端停止下发音频）
    //   聆听中           → 按下 = 关闭聆听 → 状态自动回 idle → 恢复时钟界面
// ⚠️ 这三段逻辑 Application::HandleToggleChatEvent() 里全都已经实现好了，
    //    所以按键只负责调 ToggleChatState()。
    void InitializeBootButton() {
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            ESP_LOGI(TAG, "BOOT 按下, 当前状态=%d", (int)app.GetDeviceState());
            // 开机按住 BOOT 进配网后，抬手会产生一次"点击"：
            //   WifiConfiguring 状态下点击会切到音频自测模式（HandleToggleChatEvent），
            //   这里把这一次消费掉，避免刚配网就被切走。
            if (boot_click_to_consume_) {
                boot_click_to_consume_ = false;
                ESP_LOGI(TAG, "BOOT 开机配网抬手：忽略这次点击");
                return;
            }
            // 开机早期按 BOOT 的反馈：设备此时还在 Starting/Connecting —— WiFi 连上
            //   要 7 秒，MQTT + TLS 握手再要 7 秒，这期间 ToggleChatState() 发起的
            //   会话建立注定失败/长时间等待，用户感受就是"按了没反应"。
            //   这里给一条屏幕提示，然后正常返回。
            const auto boot_state = app.GetDeviceState();
            if (boot_state == kDeviceStateStarting ||
                boot_state == kDeviceStateConnecting) {
if (display_ != nullptr) {
                    static_cast<OledDisplay*>(display_)->ShowNotice("网络连接中，请稍候");
                }
                ESP_LOGW(TAG, "BOOT 按下但系统未就绪（state=%d，仍在连接服务），已提示等待",
                         (int)boot_state);
                return;
            }
            app.ToggleChatState();
        });

        // 双击 BOOT：切换屏幕显示模式（唤醒后的文字 / 表情）
        //   ⚠️ 单击和双击不冲突：iot_button 在判定为双击时不会再发 SINGLE_CLICK 事件。
        //   状态持久化到 NVS，下次开机记住。
        boot_button_.OnDoubleClick([this]() {
            auto* od = static_cast<OledDisplay*>(display_);
            if (od == nullptr) return;
            const bool next = !od->IsChatTextMode();
            od->SetChatTextMode(next);
            Settings settings("display", true);
            settings.SetBool("chat_text", next);
            ESP_LOGI(TAG, "BOOT 双击：屏幕模式 -> %s", next ? "文字" : "表情");
        });
    }

    // ── MCP 语音工具：只保留网络信息 ──────────────────────────────────
    //   已删除 7 个电机/测距工具：
    //     self.sensor.get_distance / self.car.safety / self.car.explore
//     self.motor.stop / self.motor.drive / self.motor.sequence / self.car.act
    //   ⚠️ 少一个工具就少一段 tools/list 报文，C3 无 PSRAM、堆很紧，
    //      报文变短对连接稳定性有实际好处。
    void RegisterMcpTools() {
        auto& mcp = McpServer::GetInstance();

        mcp.AddTool("self.network.get_ip",
            "Get current WiFi IP address",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                esp_netif_ip_info_t ip;
                if (esp_netif_get_ip_info(esp_netif_get_handle_from_ifkey("WIFI_STA_DEF"), &ip) == ESP_OK) {
                    char buf[16];
                    snprintf(buf, sizeof(buf), IPSTR, IP2STR(&ip.ip));
                    return std::string("IP: ") + buf;
                }
                return std::string("not connected");
            });
    }

public:
    CompactWifiBoard() : boot_button_(BOOT_BUTTON_GPIO) {
        // 复位原因打在日志里（0=未知 1=上电 3=软复位 4=panic 5=中断看门狗
        // 6=任务看门狗 7=看门狗 9=掉电/BOD）。排查"不断重启"时先看这一行。
        ESP_LOGW(TAG, "reset reason=%d", (int)esp_reset_reason());
// 开机瞬间按住 BOOT → 重新配网（TryWifiConnect 里会查这个标志）。
        //   必须在 WiFi 初始化之前采样完；16ms 的采样对上电时序没有影响。
        boot_cfg_key_held_ = SampleBootKeyAtPowerOn();
        boot_click_to_consume_ = boot_cfg_key_held_;
        if (boot_cfg_key_held_) {
            ESP_LOGW(TAG, "BOOT held at power-on -> will enter WiFi config mode");
        }

        // 把未捕获 C++ 异常的调用栈打出来，否则 panic 只留一行 abort 地址。
        std::set_terminate([]() {
            ESP_LOGE(TAG, "!!! uncaught C++ exception -> std::terminate");
            esp_backtrace_print(32);
            abort();
        });

        // ⚠️ 电机方向脚必须显式拉低：改造后没有人初始化它们了。
        //   GPIO2 是 C3 的 strapping 脚，复位后内部**带上拉** → MX1508 读到
        //   IN1=1 / IN2≈0 → 左轮正转，车就一直往前跑。
        //   4 个脚全设为输出低 + 内部下拉 → IN1..IN4 全 0 → Coast，轮子不转。
        {
            gpio_config_t io = {};
            io.pin_bit_mask = (1ULL << GPIO_NUM_1) | (1ULL << GPIO_NUM_2) |
                              (1ULL << GPIO_NUM_3) | (1ULL << GPIO_NUM_7);
            io.mode = GPIO_MODE_OUTPUT;
            io.pull_up_en = GPIO_PULLUP_DISABLE;
            io.pull_down_en = GPIO_PULLDOWN_ENABLE;
            io.intr_type = GPIO_INTR_DISABLE;
            gpio_config(&io);
            gpio_set_level(GPIO_NUM_1, 0);   // 左 IN2
            gpio_set_level(GPIO_NUM_2, 0);   // 左 IN1（strapping 脚，重点）
            gpio_set_level(GPIO_NUM_3, 0);   // 右 IN3
            gpio_set_level(GPIO_NUM_7, 0);   // 右 IN4
            ESP_LOGW(TAG, "motor pins forced LOW (1/2/3/7) -> MX1508 coast");
        }
        // ⚠️ 改造后不再有电机，初始化只剩：显示总线 → OLED → MCP 工具 → 按键
        InitializeDisplayI2c();
        // ⚠️ 不要在启动时做全总线扫描：112 个地址 × 50ms 超时 = 最坏 5.6 秒，
        //   而且会在 OLED 上电复位期间反复打扰总线（实测扫描后 OLED 直接不 ACK）。
        InitializeSsd1306Display();
        RegisterMcpTools();
        InitializeBootButton();
    }

    // WifiBoard 钩子：开机按着 BOOT → 跳过已保存 SSID，直接进配网 AP 模式。
    //   ⚠️ 必须**一次性**：TryWifiConnect() 在每次配网保存后都会再次调用，
    //   标志不复位就会"保存完凭据又立刻进配网"，永远连不上。
bool IsBootConfigKeyHeld() override {
        if (!boot_cfg_key_held_) return false;
        boot_cfg_key_held_ = false;
        return true;
    }

    virtual AudioCodec* GetAudioCodec() override {
#ifdef AUDIO_I2S_METHOD_SIMPLEX
        static NoAudioCodecSimplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_SPK_GPIO_BCLK, AUDIO_I2S_SPK_GPIO_LRCK, AUDIO_I2S_SPK_GPIO_DOUT,
            AUDIO_I2S_MIC_GPIO_SCK, AUDIO_I2S_MIC_GPIO_WS, AUDIO_I2S_MIC_GPIO_DIN);
        return &audio_codec;
#else
        static NoAudioCodecDuplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN);
        return &audio_codec;
#endif
    }

    virtual Display* GetDisplay() override { return display_; }
};

DECLARE_BOARD(CompactWifiBoard);

// ════════════════════════════════════════════════════════════════════════
//  以下是主程序 / 网页服务仍会调用的 C 接口。
//  ⚠️ 这四个**必须保留**，留成空实现即可，作用有两条：
//    ① web_server.cc 有两处直接调用、**没有判空**，删掉符号会链接失败：
//         HandleMotorActionForEmotion(...)  —— 见 web_server.cc ~651/662 行
//         HandleMotorActionForDance(...)    —— 见 web_server.cc ~655 行
//    ② HandleMotorExecuteByEnum / HandleMotorStop 在 application.cc 是 weak 判空调用；
//       保留符号后，SetRealtimeMotorCommand() 会走"转发板级"分支直接返回，
//       **永远不会落入它自己的 gpio_config(MOTOR_LF/LB/RF/RB 默认 GPIO12/13/14)**
//       兜底逻辑 —— 那是 ESP32-C3 上不存在/会被 USB 占用的脚，会崩。
//  其余电机/测距符号（Dance 带时长版、Steer、正反/左右校准、距离阈值、
//  距离状态 JSON、全局速度上限回调）调用方全都做过判空或由 application.cc
//  强实现提供，已全部删除，无需空壳。
// ════════════════════════════════════════════════════════════════════════

// 收到的"情绪动作"什么都不做：表情已由 display->SetEmotion() 上屏，
//   这里不再驱动任何车身动作。
extern "C" void HandleMotorActionForEmotion(const char* emotion) {
    (void)emotion;
}

// 收到的"舞蹈"请求什么都不做。
extern "C" void HandleMotorActionForDance(uint8_t speed_percent) {
    (void)speed_percent;
}

// 网页车身按钮 / application 四象限转发：留空 = 收到动作指令不执行。
extern "C" void HandleMotorExecuteByEnum(int motor_action, int speed, int duration_ms) {
    (void)motor_action; (void)speed; (void)duration_ms;
}

// 立即停车指令：留空。
extern "C" void HandleMotorStop() {
}

// 弱符号：web_server 收到 {t:"interrupt"} 时调用（与板载 BOOT 键同语义）
//   空闲/待机 → 唤醒进入聆听；说话中 → 打断（AbortSpeaking）；聆听中 → 关闭回 idle
//   走 Application::ToggleChatState()，内部用 MAIN_EVENT_TOGGLE_CHAT 事件组
//   异步派发到 main 任务处理，不阻塞 httpd 任务（响应延迟 < 5ms）
// ⚠️ 这个属于语音对话功能，**不要删**。
extern "C" void HandleBoardToggleChat() {
    auto& app = Application::GetInstance();
    app.ToggleChatState();
}
