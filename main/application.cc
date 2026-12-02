#include "application.h"
#include "board.h"
#include "display.h"
#include "system_info.h"
#include "audio_codec.h"
#include "mqtt_protocol.h"
#include "websocket_protocol.h"
#include "assets/lang_config.h"
#include "mcp_server.h"
#include "assets.h"
#include "settings.h"
#include "wallpaper.h"
#include "web_server/web_server.h"

#include <cstring>
#include <esp_log.h>
#include <cJSON.h>
#include <driver/ledc.h>
#include <driver/gpio.h>
#include <arpa/inet.h>
#include <font_awesome.h>
#include <tuple>

#define TAG "Application"
// 包含板级引脚配置（由选定的 board 提供的 config.h）
// 使用 __has_include 避免在静态分析时因文件不可用导致错误
#if defined(__has_include)
#  if __has_include("config.h")
#    include "config.h"
#  endif
#else
/* __has_include not available; rely on build system to provide config.h */
#endif

// Test comment to trigger reanalysis
// 说明（中文）：
// 该文件实现设备的主应用逻辑，包括：
// - 设备初始化（显示、音频、网络、OTA 等）
// - 主事件循环（处理定时、网络、音频、状态变化等）
// - 协议初始化与消息处理（MQTT/WebSocket）
// - 将服务器下发的情绪（emotion）映射为电机动作并调度执行
// 注：电机动作通过消息队列发送到 `MotorControlTask` 在单独任务中执行，避免阻塞主循环。
// Motor control functions - only available on qebabe-xiaoche board
// These are declared as weak externs and will be resolved at link time
extern "C" void HandleMotorActionForEmotion(const char* emotion) __attribute__((weak));
extern "C" void (*HandleMotorActionForEmotionPtr)(const char* emotion) __attribute__((weak));
extern "C" void (*HandleMotorIdleActionPtr)(void) __attribute__((weak));

// 电机接线修正弱符号（compact_wifi_board.cc 定义；必须 extern "C" 否则 mangled 对不上）
extern "C" void SetMotorInvertLeft(bool v) __attribute__((weak));
extern "C" void SetMotorInvertRight(bool v) __attribute__((weak));
extern "C" void SetMotorSwapLr(bool v) __attribute__((weak));

// C3 小车板（qebabe-xiaoche-c3）实现的真实电机执行/停车。
//   关键：该板电机接在 GPIO 0/1/3/7（config.h），Motor2WD 用 LEDC 通道 0-3；
//   而 Application 4 象限 PWM 用的 GPIO 12/13/14/21 根本没接线，却抢同样的
//   LEDC 通道 0-3 → 一旦 4 象限路径被触发，Motor2WD 的通道会被重新绑定到
//   空脚，所有电机控制永久失效（直到重启）。
//   所以 4 象限路径必须转发给板子的 Motor2WD，绝不碰自己的 LEDC。
extern "C" void HandleMotorExecuteByEnum(int motor_action, int speed, int duration_ms) __attribute__((weak));
extern "C" void HandleMotorStop() __attribute__((weak));

// Motor action queue for sequential execution
#include <queue>
#include <mutex>
// Motor control task (deprecated - now using global functions)

// Motor action flags for state-based actions


Application::Application() {
    event_group_ = xEventGroupCreate();

    // 构造函数说明（中文）：
    // 创建事件组、定时器等基础资源。实际的电机队列和任务在 Initialize() 中创建，
    // 以保证硬件和系统资源已完成初始化。

    // 初始化Web服务器
    web_server_ = std::make_unique<WebServer>();

    // 加载电机动作配置
    LoadMotorActionConfig();

#if CONFIG_USE_DEVICE_AEC && CONFIG_USE_SERVER_AEC
#error "CONFIG_USE_DEVICE_AEC and CONFIG_USE_SERVER_AEC cannot be enabled at the same time"
#elif CONFIG_USE_DEVICE_AEC
    aec_mode_ = kAecOnDeviceSide;
#elif CONFIG_USE_SERVER_AEC
    aec_mode_ = kAecOnServerSide;
#else
    aec_mode_ = kAecOff;
#endif

    esp_timer_create_args_t clock_timer_args = {
            .callback = [](void* arg) -> void {
            Application* app = (Application*)arg;
            xEventGroupSetBits(app->event_group_, MAIN_EVENT_CLOCK_TICK);
},
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "clock_timer",
        .skip_unhandled_events = true
    };
    esp_timer_create(&clock_timer_args, &clock_timer_handle_);

    // Motor control queue and task will be created in Initialize() to ensure proper initialization
}

Application::~Application() {
    if (clock_timer_handle_ != nullptr) {
        esp_timer_stop(clock_timer_handle_);
        esp_timer_delete(clock_timer_handle_);
    }

    // Removed old motor control task and queue cleanup - now using unified PWM system

    vEventGroupDelete(event_group_);
}

bool Application::SetDeviceState(DeviceState state) {
    return state_machine_.TransitionTo(state);
}

void Application::Initialize() {
    auto& board = Board::GetInstance();
    SetDeviceState(kDeviceStateStarting);

    // ⚠️ 打印上次复位原因：排查"玩着玩着莫名重启"时这是最关键的一行。
    //   ESP_RST_PANIC / INT_WDT / TASK_WDT → 崩了或死循环
    //   ESP_RST_BROWNOUT                   → 欠压（电机堵转时电流骤增很常见）
    //   ESP_RST_POWERON / ESP_RST_SW       → 正常上电或软件重启（烧录后就是这种）
{
        esp_reset_reason_t why = esp_reset_reason();
        const char* txt = "?";
        switch (why) {
            case ESP_RST_POWERON:  txt = "POWERON(上电)";        break;
            case ESP_RST_SW:       txt = "SW(软件重启)";        break;
            case ESP_RST_PANIC:    txt = "PANIC(崩溃!)";        break;
            case ESP_RST_INT_WDT:  txt = "INT_WDT(中断看门狗!)"; break;
            case ESP_RST_TASK_WDT: txt = "TASK_WDT(任务看门狗!)"; break;
            case ESP_RST_BROWNOUT: txt = "BROWNOUT(欠压!)";     break;
            default: break;
        }
        // ⚠️ 关键：把复位原因写进 NVS，供「拔掉串口才复现」的场景回溯。
        //   之前一直查不出"语音唤醒就重启"，根本原因是排查方式本身有矛盾：
        //     要抓日志就必须插串口 → USB 一供电电压充足 → 问题不复现。
        //   现在每次启动先读出上次记录再写入本次，形成历史链。
        //   用法：拔线用电池玩到重启 → 插上串口 → 开机日志会显示
        //         "上次=N"，N 就是崩溃时的真实原因（BROWNOUT 还是 PANIC）。
        Settings boot_diag("boot_diag", false);
        const int boot_cnt = boot_diag.GetInt("count", 0);
        const int rst_last = boot_diag.GetInt("last_rst", -1);
ESP_LOGW(TAG, "复位原因: %s (%d) | 启动计数=%d | 上一次复位=%d",
                 txt, (int)why, boot_cnt + 1, rst_last);
        boot_diag.SetInt("last_rst", (int)why);
        boot_diag.SetInt("count", boot_cnt + 1);
    }

    // Setup the display
    auto display = board.GetDisplay();

    // Print board name/version info
    display->SetChatMessage("system", SystemInfo::GetUserAgent().c_str());

    // 眼睛模式：对话时显示动画表情，待机显示时钟。
    // 注意：这里只设标志、不调 SetDisplayMode——否则会立即点亮眼睛，
    // 开机就变成表情画面（我们要的是：开机原有初始化界面 → 待机时钟 → 对话表情）
    display_mode_ = kDisplayModeEyeOnly;
    // ⚠️ 改：原代码 SetAnimatedEmotionMode(true) 让开机头 50ms 看到眼睛闪一下
    //    （refresh timer 50ms 周期，在第一次 state change 之前就会刷一帧眼睛）。
    //    改为 false：初始显示时钟，HandleStateChangedEvent 的统一规则会在
    //    state 切到 listening/speaking 时才置 true 切到眼睛。
    display->SetAnimatedEmotionMode(false);
    ESP_LOGI("Application", "Animated emotion mode: clock by default, eyes on listening/speaking");

    // 加载用户上传的壁纸（若有）并应用为背景
    Wallpaper::GetInstance().LoadAndApply(display);
// Initialize 说明（中文）：
    // 该函数负责完成设备的整体初始化：
    // 1. 初始化显示和音频服务
    // 2. 注册音频回调（唤醒词、VAD 等）
    // 3. 启动时钟定时器以更新状态栏
    // 4. 初始化 MCP 服务工具（调试/远程控制）
    // 5. 设置网络事件回调并异步启动网络

    // Setup the audio service
    auto codec = board.GetAudioCodec();
    audio_service_.Initialize(codec);
    audio_service_.Start();

    AudioServiceCallbacks callbacks;
    callbacks.on_send_queue_available = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_SEND_AUDIO);
    };
    callbacks.on_wake_word_detected = [this](const std::string& wake_word) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_WAKE_WORD_DETECTED);
    };
    callbacks.on_vad_change = [this](bool speaking) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_VAD_CHANGE);
    };
    audio_service_.SetCallbacks(callbacks);

    // Add state change listeners
    state_machine_.AddStateChangeListener([this](DeviceState old_state, DeviceState new_state) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_STATE_CHANGED);
});

    // Start the clock timer to update the status bar
    esp_timer_start_periodic(clock_timer_handle_, 1000000);

    // Add MCP common tools (only once during initialization)
    auto& mcp_server = McpServer::GetInstance();
    mcp_server.AddCommonTools();
    mcp_server.AddUserOnlyTools();

    // Set network event callback for UI updates and network state handling
    board.SetNetworkEventCallback([this](NetworkEvent event, const std::string& data) {
        auto display = Board::GetInstance().GetDisplay();
        
        switch (event) {
            case NetworkEvent::Scanning:
                display->ShowNotification(Lang::Strings::SCANNING_WIFI, 30000);
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::Connecting: {
                if (data.empty()) {
                    // Cellular network - registering without carrier info yet
                    display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
} else {
                    // WiFi or cellular with carrier info
                    std::string msg = Lang::Strings::CONNECT_TO;
                    msg += data;
                    msg += "...";
                    display->ShowNotification(msg.c_str(), 30000);
                }
                break;
            }
            case NetworkEvent::Connected: {
                std::string msg = Lang::Strings::CONNECTED_TO;
                msg += data;
                display->ShowNotification(msg.c_str(), 30000);
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_CONNECTED);
                break;
            }
            case NetworkEvent::Disconnected:
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::WifiConfigModeEnter:
                // WiFi config mode enter is handled by WifiBoard internally
                break;
            case NetworkEvent::WifiConfigModeExit:
// WiFi config mode exit is handled by WifiBoard internally
                break;
            // Cellular modem specific events
            case NetworkEvent::ModemDetecting:
                display->SetStatus(Lang::Strings::DETECTING_MODULE);
                break;
            case NetworkEvent::ModemErrorNoSim:
                Alert(Lang::Strings::ERROR, Lang::Strings::PIN_ERROR, "triangle_exclamation", Lang::Sounds::OGG_ERR_PIN);
                break;
            case NetworkEvent::ModemErrorRegDenied:
                Alert(Lang::Strings::ERROR, Lang::Strings::REG_ERROR, "triangle_exclamation", Lang::Sounds::OGG_ERR_REG);
                break;
            case NetworkEvent::ModemErrorInitFailed:
                display->SetStatus(Lang::Strings::DETECTING_MODULE);
                display->SetChatMessage("system", Lang::Strings::DETECTING_MODULE);
                break;
            case NetworkEvent::ModemErrorTimeout:
                display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
break;
        }
    });

    // Start network asynchronously
    board.StartNetwork();

    // Update the status bar immediately to show the network state
    display->UpdateStatusBar(true);
}

// 显示模式相关方法实现
void Application::SetDisplayMode(DisplayMode mode) {
    if (display_mode_ != mode) {
        display_mode_ = mode;
        ESP_LOGI("Application", "Display mode changed to: %s",
                 mode == kDisplayModeDefault ? "Default" : "Eye Only");

        // 根据显示模式更新显示器状态
        auto display = Board::GetInstance().GetDisplay();
        if (mode == kDisplayModeEyeOnly) {
            // 眼睛模式：启用动画表情，隐藏文字
            display->SetAnimatedEmotionMode(true);
            display->SetStatus("");  // 清空状态文字
            display->SetChatMessage("system", "");  // 清空聊天消息
            display->SetHideSubtitle(true);  // 隐藏底部字幕，纯眼睛画面
        } else {
            // 默认模式：根据当前状态显示相应内容
            display->SetAnimatedEmotionMode(false);
            display->SetHideSubtitle(false);  // 恢复底部字幕
// 重新设置当前状态的显示内容
            HandleStateChangedEvent();
        }
    }
}

void Application::ToggleDisplayMode() {
    DisplayMode new_mode = (display_mode_ == kDisplayModeDefault) ?
                           kDisplayModeEyeOnly : kDisplayModeDefault;
    SetDisplayMode(new_mode);
}

void Application::Run() {
    const EventBits_t ALL_EVENTS = 
        MAIN_EVENT_SCHEDULE |
        MAIN_EVENT_SEND_AUDIO |
        MAIN_EVENT_WAKE_WORD_DETECTED |
        MAIN_EVENT_VAD_CHANGE |
        MAIN_EVENT_CLOCK_TICK |
        MAIN_EVENT_ERROR |
        MAIN_EVENT_NETWORK_CONNECTED |
        MAIN_EVENT_NETWORK_DISCONNECTED |
        MAIN_EVENT_TOGGLE_CHAT |
        MAIN_EVENT_START_LISTENING |
        MAIN_EVENT_STOP_LISTENING |
        MAIN_EVENT_ACTIVATION_DONE |
        MAIN_EVENT_STATE_CHANGED;

    while (true) {
        auto bits = xEventGroupWaitBits(event_group_, ALL_EVENTS, pdTRUE, pdFALSE, portMAX_DELAY);

        if (bits & MAIN_EVENT_ERROR) {
            SetDeviceState(kDeviceStateIdle);
Alert(Lang::Strings::ERROR, last_error_message_.c_str(), "circle_xmark", Lang::Sounds::OGG_EXCLAMATION);
        }

        if (bits & MAIN_EVENT_NETWORK_CONNECTED) {
            HandleNetworkConnectedEvent();
        }

        if (bits & MAIN_EVENT_NETWORK_DISCONNECTED) {
            HandleNetworkDisconnectedEvent();
        }

        if (bits & MAIN_EVENT_ACTIVATION_DONE) {
            HandleActivationDoneEvent();
        }

        if (bits & MAIN_EVENT_STATE_CHANGED) {
            HandleStateChangedEvent();
        }

        if (bits & MAIN_EVENT_TOGGLE_CHAT) {
            HandleToggleChatEvent();
        }

        if (bits & MAIN_EVENT_START_LISTENING) {
            HandleStartListeningEvent();
        }

        if (bits & MAIN_EVENT_STOP_LISTENING) {
            HandleStopListeningEvent();
        }

        if (bits & MAIN_EVENT_SEND_AUDIO) {
            while (auto packet = audio_service_.PopPacketFromSendQueue()) {
                if (protocol_ && !protocol_->SendAudio(std::move(packet))) {
break;
                }
            }
        }

        if (bits & MAIN_EVENT_WAKE_WORD_DETECTED) {
            HandleWakeWordDetectedEvent();
        }

        if (bits & MAIN_EVENT_VAD_CHANGE) {
            if (GetDeviceState() == kDeviceStateListening) {
                auto led = Board::GetInstance().GetLed();
                led->OnStateChanged();
            }
        }

        if (bits & MAIN_EVENT_SCHEDULE) {
            std::unique_lock<std::mutex> lock(mutex_);
            auto tasks = std::move(main_tasks_);
            lock.unlock();
            for (auto& task : tasks) {
                task();
            }
        }

        if (bits & MAIN_EVENT_CLOCK_TICK) {
            clock_ticks_++;
            auto display = Board::GetInstance().GetDisplay();
            display->UpdateStatusBar();

            // 待机时刷新时钟文本
            display->UpdateClockText();

            // Update animated emotion if enabled
            display->UpdateAnimatedEmotion();
// Handle motor idle actions (only on boards that support it)
            // Use separate motor control task to avoid stability issues
            // Trigger motor control every 30 seconds to reduce frequency
            // Removed old motor control task trigger - now using unified PWM system

            // Motor feedback is now handled in HandleStateChangedEvent() to avoid duplication
            // 内存水位打印：**前 20 秒每秒一次**，之后每 10 秒一次。
            //   ⚠️ 原来只有 10 秒一次，而实测 `minimal sram` 最低能到 5556 字节
            //      （5.5KB）—— 这个尖峰发生在开机头几秒，第一次打印（第 16 秒）
            //      早就错过了，根本看不出是哪一步吃掉的内存。
            //   前 20 秒加压到 1Hz 就能把尖峰定位到具体某一步
            //   （WiFi 启动 / 音频链路 / 唤醒词模型 / 激活任务）。
            //   定位完可以改回 10 秒。
            if (clock_ticks_ < 20 || clock_ticks_ % 10 == 0) {
                SystemInfo::PrintHeapStats();
            }
        }
    }
}

void Application::HandleNetworkConnectedEvent() {
    ESP_LOGI(TAG, "Network connected");
    auto state = GetDeviceState();
if (state == kDeviceStateStarting || state == kDeviceStateWifiConfiguring) {
        // Network is ready, start activation
        SetDeviceState(kDeviceStateActivating);
        if (activation_task_handle_ != nullptr) {
            ESP_LOGW(TAG, "Activation task already running");
            return;
        }

        xTaskCreate([](void* arg) {
            Application* app = static_cast<Application*>(arg);
            app->ActivationTask();
            app->activation_task_handle_ = nullptr;
            vTaskDelete(NULL);
        }, "activation", 4096 * 2, this, 2, &activation_task_handle_);
    }

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleNetworkDisconnectedEvent() {
    // Close current conversation when network disconnected
    auto state = GetDeviceState();
    if (state == kDeviceStateConnecting || state == kDeviceStateListening || state == kDeviceStateSpeaking) {
ESP_LOGI(TAG, "Closing audio channel due to network disconnection");
        protocol_->CloseAudioChannel();
    }

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleActivationDoneEvent() {
    ESP_LOGI(TAG, "Activation done");

    SystemInfo::PrintHeapStats();
    SetDeviceState(kDeviceStateIdle);

    has_server_time_ = ota_->HasServerTime();

    auto display = Board::GetInstance().GetDisplay();
    // 通知 OLED：是否拿到 NTP 时间（has_server_time_），让 RenderClock 显示时间而不是"NTP..."
    display->OnClockSynced(has_server_time_);
    display->OnWifiState(true);
    std::string message = std::string(Lang::Strings::VERSION) + ota_->GetCurrentVersion();
    display->ShowNotification(message.c_str());
    display->SetChatMessage("system", "");
    display->SetActivationCode("");   // 激活完成 → 撤掉验证码页，恢复时钟/表情

    // Play the success sound to indicate the device is ready
audio_service_.PlaySound(Lang::Sounds::OGG_SUCCESS);

    // Release OTA object after activation is complete
    ota_.reset();
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);

    // ⚠️ 2026-10-22 已**移除**"开机预热连接"：
    //   曾想用它把按 BOOT 的 7 秒握手提前到开机时完成，但实测它反而害事——
    //   TLS 握手需要 mbedtls 动态分配 IN/OUT 缓冲（各 4~8KB），而空闲时
    //   内存同样紧张，预连接把这次分配提前撞了一次墙：
    //     `Dynamic Impl: alloc(zu bytes) failed`
    //     `mbedtls_ssl_handshake returned -0x7F00`
    //     `MQTT: Failed to connect to endpoint`
    //   结果连正常唤醒都连不上服务器。这里是**做减法**：
    //   宁可唤醒慢 7 秒，也要能连上。等内存真正宽裕（或精简掉工具列表体积）
    //   之后再考虑预连接。

    // Start web server for remote control
    web_server_->SetMotorActionConfigCallback(
        [this]() -> WebServer::MotorActionConfig {
            const auto& config = GetMotorActionConfig();
            WebServer::MotorActionConfig ws_config;
            ws_config.forward_duration_ms = config.forward_duration_ms;
            ws_config.backward_duration_ms = config.backward_duration_ms;
ws_config.left_turn_duration_ms = config.left_turn_duration_ms;
            ws_config.right_turn_duration_ms = config.right_turn_duration_ms;
            ws_config.spin_duration_ms = config.spin_duration_ms;
            ws_config.wiggle_duration_ms = config.wiggle_duration_ms;
            ws_config.dance_duration_ms = config.dance_duration_ms;
            ws_config.quick_forward_duration_ms = config.quick_forward_duration_ms;
            ws_config.quick_backward_duration_ms = config.quick_backward_duration_ms;
            ws_config.default_speed_percent = config.default_speed_percent;
            ws_config.swap_lr = config.swap_lr;
            ws_config.invert_left = config.invert_left;
            ws_config.invert_right = config.invert_right;
            return ws_config;
        },
        [this](const WebServer::MotorActionConfig& ws_config) {
            MotorActionConfig config;
            config.forward_duration_ms = ws_config.forward_duration_ms;
            config.backward_duration_ms = ws_config.backward_duration_ms;
config.left_turn_duration_ms = ws_config.left_turn_duration_ms;
            config.right_turn_duration_ms = ws_config.right_turn_duration_ms;
            config.spin_duration_ms = ws_config.spin_duration_ms;
            config.wiggle_duration_ms = ws_config.wiggle_duration_ms;
            config.dance_duration_ms = ws_config.dance_duration_ms;
            config.quick_forward_duration_ms = ws_config.quick_forward_duration_ms;
            config.quick_backward_duration_ms = ws_config.quick_backward_duration_ms;
            config.default_speed_percent = ws_config.default_speed_percent;
            // 保留当前接线修正标志（POST 未提交时不清空）
            config.swap_lr = ws_config.swap_lr;
            config.invert_left = ws_config.invert_left;
            config.invert_right = ws_config.invert_right;
            SetMotorActionConfig(config);
        }
    );

    if (web_server_->Start(80)) {
        ESP_LOGI(TAG, "Web server started successfully on port 80");
        display->ShowNotification("Web控制已启用", 2000);
// Initialize MotorController PWM after web server is ready
        // (LEDC should be fully initialized by now)
        // For now, we'll rely on the fact that CompactWifiBoard is the only board type
        // and PWM will be initialized when motor control is first used
    } else {
        ESP_LOGE(TAG, "Failed to start web server");
        display->ShowNotification("Web控制启动失败", 2000);
    }
}

void Application::ActivationTask() {
    // Create OTA object for activation process
    ota_ = std::make_unique<Ota>();

    // Check for new assets version
    CheckAssetsVersion();

    // Check for new firmware version
    CheckNewVersion();

    // Initialize the protocol
    InitializeProtocol();

    // Signal completion to main loop
    xEventGroupSetBits(event_group_, MAIN_EVENT_ACTIVATION_DONE);
}

void Application::CheckAssetsVersion() {
    // Only allow CheckAssetsVersion to be called once
    if (assets_version_checked_) {
        return;
    }
    assets_version_checked_ = true;
auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto& assets = Assets::GetInstance();

    if (!assets.partition_valid()) {
        ESP_LOGW(TAG, "Assets partition is disabled for board %s", BOARD_NAME);
        return;
    }
    
    Settings settings("assets", true);
    // Check if there is a new assets need to be downloaded
    std::string download_url = settings.GetString("download_url");

    if (!download_url.empty()) {
        settings.EraseKey("download_url");

        char message[256];
        snprintf(message, sizeof(message), Lang::Strings::FOUND_NEW_ASSETS, download_url.c_str());
        Alert(Lang::Strings::LOADING_ASSETS, message, "cloud_arrow_down", Lang::Sounds::OGG_UPGRADE);
        
        // Wait for the audio service to be idle for 3 seconds
        vTaskDelay(pdMS_TO_TICKS(3000));
        SetDeviceState(kDeviceStateUpgrading);
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        display->SetChatMessage("system", Lang::Strings::PLEASE_WAIT);
bool success = assets.Download(download_url, [display](int progress, size_t speed) -> void {
            std::thread([display, progress, speed]() {
                char buffer[32];
                snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
                display->SetChatMessage("system", buffer);
            }).detach();
        });

        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        vTaskDelay(pdMS_TO_TICKS(1000));

        if (!success) {
            Alert(Lang::Strings::ERROR, Lang::Strings::DOWNLOAD_ASSETS_FAILED, "circle_xmark", Lang::Sounds::OGG_EXCLAMATION);
            vTaskDelay(pdMS_TO_TICKS(2000));
            SetDeviceState(kDeviceStateActivating);
            return;
        }
    }

    // Apply assets
    assets.Apply();
    display->SetChatMessage("system", "");
    display->SetEmotion("microchip_ai");
}

void Application::CheckNewVersion() {
    const int MAX_RETRY = 10;
    int retry_count = 0;
    int retry_delay = 10; // Initial retry delay in seconds
auto& board = Board::GetInstance();
    while (true) {
        auto display = board.GetDisplay();
        display->SetStatus(Lang::Strings::CHECKING_NEW_VERSION);

        esp_err_t err = ota_->CheckVersion();
        if (err != ESP_OK) {
            retry_count++;
            if (retry_count >= MAX_RETRY) {
                ESP_LOGE(TAG, "Too many retries, exit version check");
                return;
            }

            char error_message[128];
            snprintf(error_message, sizeof(error_message), "code=%d, url=%s", err, ota_->GetCheckVersionUrl().c_str());
            char buffer[256];
            snprintf(buffer, sizeof(buffer), Lang::Strings::CHECK_NEW_VERSION_FAILED, retry_delay, error_message);
            Alert(Lang::Strings::ERROR, buffer, "cloud_slash", Lang::Sounds::OGG_EXCLAMATION);

            ESP_LOGW(TAG, "Check new version failed, retry in %d seconds (%d/%d)", retry_delay, retry_count, MAX_RETRY);
            for (int i = 0; i < retry_delay; i++) {
                vTaskDelay(pdMS_TO_TICKS(1000));
if (GetDeviceState() == kDeviceStateIdle) {
                    break;
                }
            }
            retry_delay *= 2; // Double the retry delay
            continue;
        }
        retry_count = 0;
        retry_delay = 10; // Reset retry delay

        if (ota_->HasNewVersion()) {
            if (UpgradeFirmware(ota_->GetFirmwareUrl(), ota_->GetFirmwareVersion())) {
                return; // This line will never be reached after reboot
            }
            // If upgrade failed, continue to normal operation
        }

        // No new version, mark the current version as valid
        ota_->MarkCurrentVersionValid();
        if (!ota_->HasActivationCode() && !ota_->HasActivationChallenge()) {
            // Exit the loop if done checking new version
            break;
        }

        display->SetStatus(Lang::Strings::ACTIVATION);
        // Activation code is shown to the user and waiting for the user to input
        if (ota_->HasActivationCode()) {
ShowActivationCode(ota_->GetActivationCode(), ota_->GetActivationMessage());
        }

        // This will block the loop until the activation is done or timeout
        for (int i = 0; i < 10; ++i) {
            ESP_LOGI(TAG, "Activating... %d/%d", i + 1, 10);
            esp_err_t err = ota_->Activate();
            if (err == ESP_OK) {
                break;
            } else if (err == ESP_ERR_TIMEOUT) {
                vTaskDelay(pdMS_TO_TICKS(3000));
            } else {
                vTaskDelay(pdMS_TO_TICKS(10000));
            }
            if (GetDeviceState() == kDeviceStateIdle) {
                break;
            }
        }
    }

    // Removed old motor control queue and task - now using unified PWM system
}

void Application::InitializeProtocol() {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto codec = board.GetAudioCodec();

    display->SetStatus(Lang::Strings::LOADING_PROTOCOL);

    if (ota_->HasMqttConfig()) {
protocol_ = std::make_unique<MqttProtocol>();
    } else if (ota_->HasWebsocketConfig()) {
        protocol_ = std::make_unique<WebsocketProtocol>();
    } else {
        ESP_LOGW(TAG, "No protocol specified in the OTA config, using MQTT");
        protocol_ = std::make_unique<MqttProtocol>();
    }

    protocol_->OnConnected([this]() {
        DismissAlert();
    });

    protocol_->OnNetworkError([this](const std::string& message) {
        last_error_message_ = message;
        xEventGroupSetBits(event_group_, MAIN_EVENT_ERROR);
    });
    
    protocol_->OnIncomingAudio([this](std::unique_ptr<AudioStreamPacket> packet) {
        if (GetDeviceState() == kDeviceStateSpeaking) {
            audio_service_.PushPacketToDecodeQueue(std::move(packet));
        }
    });
    
    protocol_->OnAudioChannelOpened([this, codec, &board]() {
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        if (protocol_->server_sample_rate() != codec->output_sample_rate()) {
            ESP_LOGW(TAG, "Server sample rate %d does not match device output sample rate %d, resampling may cause distortion",
protocol_->server_sample_rate(), codec->output_sample_rate());
        }
    });
    
    protocol_->OnAudioChannelClosed([this, &board]() {
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        // ⚠️ 2026-10-20：这里**不能**立刻切回 idle。
        //   超时退出唤醒时，服务端说完"我休息了拜拜"就关闭音频通道，但设备端
        //   解码/播放队列里往往还有没播完的音频。而上面 OnIncomingAudio 只在
        //   kDeviceStateSpeaking 状态才收包 —— 状态一变成 idle，剩下的音频包
        //   全部被丢弃 → 语音说到一半被截断；同时 SetChatMessage("system","")
        //   又让屏幕提前跳回待机时钟。这就是"超时退出打断语音"的真正原因。
        //   所以先等音频真正播完（AudioService::IsIdle() = 4 个队列全空）再切。
        //   ⚠️ 不能用 vTaskDelay 在主循环里等：Schedule 跑在主循环，阻塞它会让
        //   唤醒词/网络/屏幕所有事件全卡住。开个临时线程轮询即可。
        std::thread([this]() {
            for (int i = 0; i < 100; ++i) {     // 最多等 10s，留个上限免得永久挂着
                if (audio_service_.IsIdle()) break;
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            Schedule([this]() {
                auto display = Board::GetInstance().GetDisplay();
display->SetChatMessage("system", "");
                SetDeviceState(kDeviceStateIdle);
            });
        }).detach();
    });
    
    // OnIncomingJson 回调（中文说明）：
    // 该回调处理来自服务器的 JSON 消息，消息类型包括：
    // - tts: 文本到语音控制（开始/停止/句子开始）
    // - stt: 识别结果（显示用户文本）
    // - llm: 语言模型输出，包含 emotion 字段，用于驱动电机动作和显示表情
    // - mcp: MCP 协议消息
    // - system: 系统命令（例如 reboot）
    // - alert: 弹出通知（包含 status/message/emotion）
    protocol_->OnIncomingJson([this, display](const cJSON* root) {
        // 将收到的原始 JSON 打印到串口，便于调试
        char* json_str = cJSON_PrintUnformatted(root);
        if (json_str != nullptr) {
            ESP_LOGI(TAG, "Received JSON message: %s", json_str);
            cJSON_free(json_str);
        }

        // 开始解析 JSON 字段 type 并分发处理逻辑
        auto type = cJSON_GetObjectItem(root, "type");
        if (strcmp(type->valuestring, "tts") == 0) {
            auto state = cJSON_GetObjectItem(root, "state");
            if (strcmp(state->valuestring, "start") == 0) {
Schedule([this]() {
                    aborted_ = false;
                    SetDeviceState(kDeviceStateSpeaking);
                });
            } else if (strcmp(state->valuestring, "stop") == 0) {
                Schedule([this]() {
                    // 一句话/一首歌播完 → 退出音乐界面、嘴停止开合
                    auto disp = Board::GetInstance().GetDisplay();
                    disp->SetMusicMode(false);
                    disp->SetSpeaking(false);
                    disp->SetSongName("");
                    if (GetDeviceState() == kDeviceStateSpeaking) {
                        if (listening_mode_ == kListeningModeManualStop) {
                            SetDeviceState(kDeviceStateIdle);
                        } else {
                            SetDeviceState(kDeviceStateListening);
                        }
                    }
                });
            } else if (strcmp(state->valuestring, "sentence_start") == 0) {
                auto text = cJSON_GetObjectItem(root, "text");
if (cJSON_IsString(text)) {
                    ESP_LOGI(TAG, "<< %s", text->valuestring);
                    // 🎵 音乐检测：服务端播 AI 歌曲时，会在歌词之前先下发一条
                    //    "% play_music..." 的 sentence_start（搜歌阶段是 "% search_music..."）。
                    //    音乐本身是当作 TTS 音频流下发的，设备端从音频层面
                    //    分不出「唱歌」和「说话」，只能靠这条文字标记来识别。
                    bool is_music = (strstr(text->valuestring, "play_music") != nullptr);
                    // ⚠️ 服务端用 "% xxx" 下发内部指令：play_music / search_music /
                    //   get_weather / MCP 工具调用 … 全都不是给用户看的内容。
                    //   原来只拦 play_music，实测 "% get_weather..." 会直接被当成
                    //   助手文字画到 OLED 上（日志：chat msg role=assistant len=16）。
                    const bool is_internal_cmd = (text->valuestring[0] == '%');
                    // 服务端在 play_music 标记之后紧接着下发的第一条文本就是歌名
                    // （实测顺序：% search_music... → % play_music... → 《歌名》→ 歌词…）
                    static bool music_name_pending = false;
bool grab_name = music_name_pending;
                    music_name_pending = is_music;
                Schedule([display, message = std::string(text->valuestring), is_music, grab_name, is_internal_cmd]() {
                    if (is_music) {
                        // 切到音乐界面；这条是内部指令，不要当聊天文字显示出来
                        display->SetMusicMode(true);
                        return;
                    }
                    if (grab_name) {
                        display->SetSongName(message.c_str());
                        return;
                    }
                    // 普通说话：通知屏幕让嘴跟着轻微开合，不然说话时脸是静止的
                    display->SetSpeaking(true);
                    // 内部指令（% get_weather / % search_music / MCP 调用 …）到此为止：
                    //   嘴可以动，但绝不当文字内容显示出来。
                    if (is_internal_cmd) return;
                    // 在动画表情模式下不显示聊天消息
                    //   ⚠️ 例外：屏幕明确要求显示对话文字时放行。EyeOnly 模式在
                    //   listening/speaking 会被 1300-1304 打开 animated，这条判断会把
//   助手文本整条拦掉 → 永远是眼睛，看不到字（实测就是这个症状）。
                    if (!display->IsAnimatedEmotionMode() || display->WantsChatText()) {
                        display->SetChatMessage("assistant", message.c_str());
                    }
                });
                }
            }
        } else if (strcmp(type->valuestring, "stt") == 0) {
            auto text = cJSON_GetObjectItem(root, "text");
            if (cJSON_IsString(text)) {
                std::string message = std::string(text->valuestring);
                ESP_LOGI(TAG, ">> %s", message.c_str());

                // 检查是否是显示模式切换命令
                bool is_display_mode_command = false;
                // ⚠️ 去掉了"文字模式 / text mode"：屏幕模式现在由网页按钮控制，
                //   留着语音关键词会误吞对话（用户说"打开文字模式"就被当成命令，
                //   user 文本直接不显示，还顺手把显示模式切换了）。
                if (message.find("切换模式") != std::string::npos ||
                    message.find("切换显示") != std::string::npos ||
                    message.find("眼睛模式") != std::string::npos ||
message.find("默认模式") != std::string::npos ||
                    message.find("change mode") != std::string::npos ||
                    message.find("eye mode") != std::string::npos) {
                    is_display_mode_command = true;
                    ESP_LOGI(TAG, "Detected display mode toggle command");
                    Schedule([this]() {
                        ToggleDisplayMode();
                    });
                }

                // ⚠️ 2026-10-20 决定：**不再把"你说的话"上屏**。
                //   服务端只在整句识别完成后才下发一次 stt（没有流式字幕），
                //   实测它比助手回复早约 1 秒到达，显示出来也只有 1 秒就被顶掉
                //   —— 用户根本来不及看，反而把真正想看的助手回复挤掉了。
                //   屏幕只保留助手回复（下面的 tts/sentence_start 分支）。
                //   stt 分支现在只剩"语音切换显示模式"这一个用途。
                (void)is_display_mode_command;
            }
        } else if (strcmp(type->valuestring, "llm") == 0) {
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(emotion)) {
std::string emotion_str = std::string(emotion->valuestring);

                // 更新显示表情
                Schedule([display, emotion_str]() {
                    display->SetEmotion(emotion_str.c_str());
                });

            }
        } else if (strcmp(type->valuestring, "mcp") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            if (cJSON_IsObject(payload)) {
                McpServer::GetInstance().ParseMessage(payload);
            }
        } else if (strcmp(type->valuestring, "system") == 0) {
            auto command = cJSON_GetObjectItem(root, "command");
            if (cJSON_IsString(command)) {
                ESP_LOGI(TAG, "System command: %s", command->valuestring);
                if (strcmp(command->valuestring, "reboot") == 0) {
                    // Do a reboot if user requests a OTA update
                    Schedule([this]() {
                        Reboot();
                    });
                } else {
                    ESP_LOGW(TAG, "Unknown system command: %s", command->valuestring);
}
            }
        } else if (strcmp(type->valuestring, "alert") == 0) {
            auto status = cJSON_GetObjectItem(root, "status");
            auto message = cJSON_GetObjectItem(root, "message");
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(status) && cJSON_IsString(message) && cJSON_IsString(emotion)) {
                Alert(status->valuestring, message->valuestring, emotion->valuestring, Lang::Sounds::OGG_VIBRATION);
            } else {
                ESP_LOGW(TAG, "Alert command requires status, message and emotion");
            }
#if CONFIG_RECEIVE_CUSTOM_MESSAGE
        } else if (strcmp(type->valuestring, "custom") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            ESP_LOGI(TAG, "Received custom message: %s", cJSON_PrintUnformatted(root));
            if (cJSON_IsObject(payload)) {
                Schedule([this, display, payload_str = std::string(cJSON_PrintUnformatted(payload))]() {
// 在动画表情模式下不显示聊天消息
                    if (!display->IsAnimatedEmotionMode()) {
                        display->SetChatMessage("system", payload_str.c_str());
                    }
                });
            } else {
                ESP_LOGW(TAG, "Invalid custom message format: missing payload");
            }
#endif
        } else {
            ESP_LOGW(TAG, "Unknown message type: %s", type->valuestring);
        }
    });
    
    protocol_->Start();
}

void Application::ShowActivationCode(const std::string& code, const std::string& message) {
    struct digit_sound {
        char digit;
        const std::string_view& sound;
    };
    static const std::array<digit_sound, 10> digit_sounds{{
        digit_sound{'0', Lang::Sounds::OGG_0},
        digit_sound{'1', Lang::Sounds::OGG_1}, 
        digit_sound{'2', Lang::Sounds::OGG_2},
        digit_sound{'3', Lang::Sounds::OGG_3},
        digit_sound{'4', Lang::Sounds::OGG_4},
        digit_sound{'5', Lang::Sounds::OGG_5},
digit_sound{'6', Lang::Sounds::OGG_6},
        digit_sound{'7', Lang::Sounds::OGG_7},
        digit_sound{'8', Lang::Sounds::OGG_8},
        digit_sound{'9', Lang::Sounds::OGG_9}
    }};

    // This sentence uses 9KB of SRAM, so we need to wait for it to finish
    Alert(Lang::Strings::ACTIVATION, message.c_str(), "link", Lang::Sounds::OGG_ACTIVATION);

    // 无屏/无喇叭板子：验证码打到串口，方便从日志获取
    ESP_LOGW(TAG, "==== 激活验证码: %s (%s) ====", code.c_str(), message.c_str());

    // 有屏的板子（C3 小车）：整屏大字显示验证码 —— 用户要照着它到 APP/控制台输入，
    //   原来只有 Alert 的 3 秒状态行，C3 的 OledDisplay 根本不渲染状态行，屏上什么都没有。
    Board::GetInstance().GetDisplay()->SetActivationCode(code.c_str());

    for (const auto& digit : code) {
        auto it = std::find_if(digit_sounds.begin(), digit_sounds.end(),
            [digit](const digit_sound& ds) { return ds.digit == digit; });
        if (it != digit_sounds.end()) {
            audio_service_.PlaySound(it->sound);
        }
    }
}

void Application::Alert(const char* status, const char* message, const char* emotion, const std::string_view& sound) {
ESP_LOGW(TAG, "Alert [%s] %s: %s", emotion, status, message);
    auto display = Board::GetInstance().GetDisplay();

    // 在动画表情模式下不显示状态文字和聊天消息，只显示表情
    if (display->IsAnimatedEmotionMode()) {
        display->SetStatus("");
        display->SetEmotion(emotion);
        // 不显示聊天消息
    } else {
        display->SetStatus(status);
        display->SetEmotion(emotion);
        display->SetChatMessage("system", message);
    }

    if (!sound.empty()) {
        audio_service_.PlaySound(sound);
    }
}

void Application::DismissAlert() {
    if (GetDeviceState() == kDeviceStateIdle) {
        auto display = Board::GetInstance().GetDisplay();
        display->SetStatus(Lang::Strings::STANDBY);
        display->SetEmotion("neutral");
        display->SetChatMessage("system", "");
    }
}

void Application::ToggleChatState() {
    xEventGroupSetBits(event_group_, MAIN_EVENT_TOGGLE_CHAT);
}

void Application::StartListening() {
    xEventGroupSetBits(event_group_, MAIN_EVENT_START_LISTENING);
}

void Application::StopListening() {
    xEventGroupSetBits(event_group_, MAIN_EVENT_STOP_LISTENING);
}

void Application::HandleToggleChatEvent() {
    auto state = GetDeviceState();
    
    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    } else if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    if (state == kDeviceStateIdle) {
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            if (!protocol_->OpenAudioChannel()) {
                return;
            }
        }

        SetListeningMode(aec_mode_ == kAecOff ? kListeningModeAutoStop : kListeningModeRealtime);
} else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
    } else if (state == kDeviceStateListening) {
        protocol_->CloseAudioChannel();
    }
}

void Application::HandleStartListeningEvent() {
    auto state = GetDeviceState();
    
    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }
    
    if (state == kDeviceStateIdle) {
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            if (!protocol_->OpenAudioChannel()) {
                return;
            }
        }

        SetListeningMode(kListeningModeManualStop);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
SetListeningMode(kListeningModeManualStop);
    }
}

void Application::HandleStopListeningEvent() {
    auto state = GetDeviceState();
    
    if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    } else if (state == kDeviceStateListening) {
        if (protocol_) {
            protocol_->SendStopListening();
        }
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleWakeWordDetectedEvent() {
    if (!protocol_) {
        return;
    }

    auto state = GetDeviceState();
    
    if (state == kDeviceStateIdle) {
        audio_service_.EncodeWakeWord();

        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            if (!protocol_->OpenAudioChannel()) {
                audio_service_.EnableWakeWordDetection(true);
                return;
            }
        }

        auto wake_word = audio_service_.GetLastWakeWord();
ESP_LOGI(TAG, "Wake word detected: %s", wake_word.c_str());
#if CONFIG_SEND_WAKE_WORD_DATA
        // Encode and send the wake word data to the server
        while (auto packet = audio_service_.PopWakeWordPacket()) {
            protocol_->SendAudio(std::move(packet));
        }
        // Set the chat state to wake word detected
        protocol_->SendWakeWordDetected(wake_word);
        SetListeningMode(aec_mode_ == kAecOff ? kListeningModeAutoStop : kListeningModeRealtime);
#else
        // Set flag to play popup sound after state changes to listening
        // (PlaySound here would be cleared by ResetDecoder in EnableVoiceProcessing)
        play_popup_on_listening_ = true;
        SetListeningMode(aec_mode_ == kAecOff ? kListeningModeAutoStop : kListeningModeRealtime);
#endif
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonWakeWordDetected);
    } else if (state == kDeviceStateActivating) {
        // Restart the activation check if the wake word is detected during activation
SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleStateChangedEvent() {
    DeviceState new_state = state_machine_.GetState();
    clock_ticks_ = 0;

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto led = board.GetLed();
    led->OnStateChanged();

    // ── Web 会话控制 + 状态广播 ──
    // 唤醒（state→listening）时开启 5 分钟控制窗口；其他状态仅广播
    if (new_state == kDeviceStateListening && web_server_) {
        web_server_->StartSession();
    }
    if (web_server_) {
        // 构建紧凑 JSON：t/s/ses/now/end
        //   s  = "idle"|"listening"|"speaking"|"connecting"|"error"
        //   ses= 5 分钟窗口是否激活
        //   now/end = 客户端用来算倒计时（与服务端时钟无关的相对时间）
        const char* s_str = "idle";
        switch (new_state) {
            case kDeviceStateListening:   s_str = "listening";  break;
            case kDeviceStateSpeaking:    s_str = "speaking";   break;
            case kDeviceStateConnecting:  s_str = "connecting"; break;
            case kDeviceStateIdle:        s_str = "idle";       break;
default:                      s_str = "idle";       break;
        }
        bool ses = web_server_->IsSessionActive();
        // 用 esp_timer 拿微秒再换毫秒——避免依赖 time() 同步状态
        int64_t now_ms = esp_timer_get_time() / 1000;
        // end = session 真实结束时间（续期时也是真实剩余时间，不是 now+5min）
        int64_t end_ms = ses ? web_server_->GetSessionEndMs() : 0;
        // 控制模式：前端需知道 ctrl=1 + ctrl_end 倒计时
        bool ctrl = web_server_->IsControlMode();
        int64_t ctrl_end_ms = ctrl ? web_server_->GetControlModeEndMs() : 0;
        // newlib-nano 不吃 %lld/%llu——改用 32 位秒数（5 分钟窗口用不着 64 位）
        //   esp_timer μs / 1_000_000 = 秒；uint32 撑 136 年，绝对够
        uint32_t now_sec = (uint32_t)(now_ms / 1000);
        uint32_t end_sec = ses ? (uint32_t)(end_ms / 1000) : 0;
        uint32_t ctrl_end_sec = ctrl ? (uint32_t)(ctrl_end_ms / 1000) : 0;
        char json[224];
        int n = snprintf(json, sizeof(json),
            "{\"t\":\"state\",\"s\":\"%s\",\"ses\":%s,\"now\":%u,\"end\":%u,\"ctrl\":%s,\"ctrl_end\":%u}",
s_str, ses ? "true" : "false", (unsigned)now_sec, (unsigned)end_sec,
            ctrl ? "true" : "false", (unsigned)ctrl_end_sec);
        if (n > 0 && n < (int)sizeof(json)) {
            web_server_->BroadcastStateJson(json);
        }
    }

    // 待机显示时钟，进入对话显示动画表情；
    // 开机 Starting/Activating 阶段保留原有初始化界面（图标 + 状态文字）
    if (new_state == kDeviceStateUnknown || new_state == kDeviceStateIdle) {
        display->ShowClock(true);
    } else if (new_state == kDeviceStateListening || new_state == kDeviceStateSpeaking) {
        display->ShowClock(false);
    }
    // 其余状态（starting/activating/upgrading）：不切换，保持当前界面

    // ⚠️ 统一动画模式规则（EyeOnly 模式专用）：
    //   - 空闲（idle/starting/activating）→ 关闭动画 → refresh timer 走 RenderClock（显示时间+IP）
    //   - 活跃（listening/speaking）    → 开启动画 → RenderFace（显示眼睛）
    //   - 默认模式：始终 false（不显示动画，依赖 SetStatus/SetEmotion 文字）
    //   原来的 idle 分支 SetAnimatedEmotionMode(true) 把空闲也锁在眼睛上，违反了"开机/待机显示时钟"的需求
    {
        bool is_active = (new_state == kDeviceStateListening || new_state == kDeviceStateSpeaking);
bool eye_only_active = (display_mode_ == kDisplayModeEyeOnly) && is_active;
        display->SetAnimatedEmotionMode(eye_only_active);
    }

    switch (new_state) {
        case kDeviceStateUnknown:
        case kDeviceStateIdle:
            if (display_mode_ == kDisplayModeEyeOnly) {
                // 眼睛模式：空闲时显示**待机时钟**（带 IP + 走秒），活跃时（listening/speaking）才显示眼睛
                // ⚠️ 改：原代码 SetAnimatedEmotionMode(true) 导致空闲也一直显示眼睛
                //    违反了"开机/待机显示时钟"的需求。空闲 false → refresh timer 走 RenderClock
                display->SetAnimatedEmotionMode(false);
                display->SetStatus("");
                display->SetChatMessage("system", "");
                display->SetEmotion("neutral");
            } else {
                // 默认模式：显示静态表情
                display->SetAnimatedEmotionMode(false);
                display->SetStatus(Lang::Strings::STANDBY);
                display->SetChatMessage("system", "");
                display->SetEmotion("neutral");
            }
audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(true);
            break;
        case kDeviceStateActivating:
            // WiFi 已连上（从 Starting 转到 Activating 之前必经 wifi 握手）
            // 通知 OledDisplay 切换到"有 WiFi"模式，RenderClock 即可显示 IP
            display->OnWifiState(true);
            break;
        case kDeviceStateConnecting:
            if (display_mode_ == kDisplayModeEyeOnly) {
                display->SetStatus("");
                display->SetChatMessage("system", "");
                display->SetEmotion("neutral");
            } else {
                display->SetStatus(Lang::Strings::CONNECTING);
                display->SetEmotion("neutral");
                display->SetChatMessage("system", "");
            }
            break;
        case kDeviceStateListening:
            if (display_mode_ == kDisplayModeEyeOnly) {
                // 眼睛模式：显示专用的聆听表情
                display->SetStatus("");
                display->SetChatMessage("system", "");
display->SetEmotion("listening");
            } else {
                // 默认模式：显示状态文字
                display->SetStatus(Lang::Strings::LISTENING);
                display->SetChatMessage("system", "");
                display->SetEmotion("neutral");
            }

            // Make sure the audio processor is running
            if (!audio_service_.IsAudioProcessorRunning()) {
                // Send the start listening command
                protocol_->SendStartListening(listening_mode_);
                audio_service_.EnableVoiceProcessing(true);
                audio_service_.EnableWakeWordDetection(false);
            }

            // Play popup sound after ResetDecoder (in EnableVoiceProcessing) has been called
            if (play_popup_on_listening_) {
                play_popup_on_listening_ = false;
                audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
            }
            break;
        case kDeviceStateSpeaking:
            if (display_mode_ == kDisplayModeEyeOnly) {
// 眼睛模式：只显示动画眼                
                display->SetStatus("");
                display->SetChatMessage("system", "");
                display->SetEmotion("happy");
            } else {
                // 默认模式：显示状态文字
                display->SetStatus(Lang::Strings::SPEAKING);
                display->SetEmotion("neutral");
            }
            // ⚠️ 原来这里无条件 SetChatMessage("system","")（"对话过程中不显示文字"），
            //   但 assistant/user 文本是通过 Schedule 异步到达的，往往落在 Speaking 之后
            //   → 被这条直接抹掉，OLED 上就是"文字一闪就没"。
            //   清空的活交给 kDeviceStateIdle（退出唤醒 / 音频通道关闭）去干，
            //   OledDisplay 正好拿这条作为"回到待机时钟"的信号。

            if (listening_mode_ != kListeningModeRealtime) {
                audio_service_.EnableVoiceProcessing(false);
                // Only AFE wake word can be detected in speaking mode
                audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
            }
            audio_service_.ResetDecoder();
            break;
        case kDeviceStateWifiConfiguring:
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(false);
            break;
        default:
            // Do nothing
            break;
    }
}

void Application::Schedule(std::function<void()>&& callback) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        main_tasks_.push_back(std::move(callback));
    }
    xEventGroupSetBits(event_group_, MAIN_EVENT_SCHEDULE);
}

void Application::AbortSpeaking(AbortReason reason) {
    ESP_LOGI(TAG, "Abort speaking");
    aborted_ = true;
    if (protocol_) {
        protocol_->SendAbortSpeaking(reason);
    }
}

void Application::SetListeningMode(ListeningMode mode) {
    listening_mode_ = mode;
    SetDeviceState(kDeviceStateListening);
}

void Application::Reboot() {
    ESP_LOGI(TAG, "Rebooting...");
    // Disconnect the audio channel
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        protocol_->CloseAudioChannel();
    }
    protocol_.reset();
    audio_service_.Stop();

    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

bool Application::UpgradeFirmware(const std::string& url, const std::string& version) {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();

    std::string upgrade_url = url;
    std::string version_info = version.empty() ? "(Manual upgrade)" : version;

    // Close audio channel if it's open
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        ESP_LOGI(TAG, "Closing audio channel before firmware upgrade");
        protocol_->CloseAudioChannel();
    }
    ESP_LOGI(TAG, "Starting firmware upgrade from URL: %s", upgrade_url.c_str());

    Alert(Lang::Strings::OTA_UPGRADE, Lang::Strings::UPGRADING, "download", Lang::Sounds::OGG_UPGRADE);
    vTaskDelay(pdMS_TO_TICKS(3000));

    SetDeviceState(kDeviceStateUpgrading);

    std::string message = std::string(Lang::Strings::NEW_VERSION) + version_info;
    // 在动画表情模式下不显示聊天消息
    if (!display->IsAnimatedEmotionMode()) {
        display->SetChatMessage("system", message.c_str());
    }

    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.Stop();
    vTaskDelay(pdMS_TO_TICKS(1000));

    bool upgrade_success = Ota::Upgrade(upgrade_url, [display](int progress, size_t speed) {
        std::thread([display, progress, speed]() {
            char buffer[32];
            snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
            display->SetChatMessage("system", buffer);
        }).detach();
    });

    if (!upgrade_success) {
        // Upgrade failed, restart audio service and continue running
        ESP_LOGE(TAG, "Firmware upgrade failed, restarting audio service and continuing operation...");
        audio_service_.Start(); // Restart audio service
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER); // Restore power save level
        Alert(Lang::Strings::ERROR, Lang::Strings::UPGRADE_FAILED, "circle_xmark", Lang::Sounds::OGG_EXCLAMATION);
        vTaskDelay(pdMS_TO_TICKS(3000));
        return false;
    } else {
        // Upgrade success, reboot immediately
        ESP_LOGI(TAG, "Firmware upgrade successful, rebooting...");
        display->SetChatMessage("system", "Upgrade successful, rebooting...");
        vTaskDelay(pdMS_TO_TICKS(1000)); // Brief pause to show message
        Reboot();
        return true;
    }
}

void Application::WakeWordInvoke(const std::string& wake_word) {
    if (!protocol_) {
        return;
    }

    auto state = GetDeviceState();

    if (state == kDeviceStateIdle) {
        audio_service_.EncodeWakeWord();

        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            if (!protocol_->OpenAudioChannel()) {
                audio_service_.EnableWakeWordDetection(true);
                return;
            }
        }

        ESP_LOGI(TAG, "Wake word detected: %s", wake_word.c_str());
#if CONFIG_USE_AFE_WAKE_WORD || CONFIG_USE_CUSTOM_WAKE_WORD
        // Encode and send the wake word data to the server
        while (auto packet = audio_service_.PopWakeWordPacket()) {
            protocol_->SendAudio(std::move(packet));
        }
        // Set the chat state to wake word detected
        protocol_->SendWakeWordDetected(wake_word);
        SetListeningMode(aec_mode_ == kAecOff ? kListeningModeAutoStop : kListeningModeRealtime);
#else
        // Set flag to play popup sound after state changes to listening
        // (PlaySound here would be cleared by ResetDecoder in EnableVoiceProcessing)
        play_popup_on_listening_ = true;
        SetListeningMode(aec_mode_ == kAecOff ? kListeningModeAutoStop : kListeningModeRealtime);
#endif
    } else if (state == kDeviceStateSpeaking) {
        Schedule([this]() {
            AbortSpeaking(kAbortReasonNone);
        });
    } else if (state == kDeviceStateListening) {
        Schedule([this]() {
            if (protocol_) {
                protocol_->CloseAudioChannel();
            }
        });
    }
}

bool Application::CanEnterSleepMode() {
    if (GetDeviceState() != kDeviceStateIdle) {
        return false;
    }

    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        return false;
    }

    if (!audio_service_.IsIdle()) {
        return false;
    }

    // Now it is safe to enter sleep mode
    return true;
}

void Application::SendMcpMessage(std::string payload) {
    // Always schedule to run in main task for thread safety
    //   按值 + move：整个链路上 payload 只被"搬"一次，不再复制。
    //   tools/list 的 payload ~6.5KB，多复制一份就会在 C3 的碎片堆上撞 bad_alloc。
    Schedule([this, payload = std::move(payload)]() {
        if (protocol_) {
            protocol_->SendMcpMessage(payload);
        }
    });
}

void Application::SetAecMode(AecMode mode) {
    aec_mode_ = mode;
    Schedule([this]() {
        auto& board = Board::GetInstance();
        auto display = board.GetDisplay();
        switch (aec_mode_) {
        case kAecOff:
            audio_service_.EnableDeviceAec(false);
            display->ShowNotification(Lang::Strings::RTC_MODE_OFF);
            break;
        case kAecOnServerSide:
            audio_service_.EnableDeviceAec(false);
            display->ShowNotification(Lang::Strings::RTC_MODE_ON);
            break;
        case kAecOnDeviceSide:
            audio_service_.EnableDeviceAec(true);
            display->ShowNotification(Lang::Strings::RTC_MODE_ON);
            break;
        }

        // If the AEC mode is changed, close the audio channel
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
    });
}

void Application::PlaySound(const std::string_view& sound) {
    audio_service_.PlaySound(sound);
}

void Application::ResetProtocol() {
    Schedule([this]() {
        // Close audio channel if opened
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
        // Reset protocol
        protocol_.reset();
    });
}


// Global function for motor control with duration (used by CompactWifiBoard)
// Priority levels: 0=low (emotion), 1=medium (speech), 2=high (MCP commands)
// ⚠️ 改造后不再驱动任何电机。web_server.cc 多处直接调用本符号、且**没有判空**，
//    必须保留符号（空实现），否则链接失败。语音/表情功能不受影响。
extern "C" void HandleMotorActionForApplication(int direction, int speed, int duration_ms, int priority) {
    (void)direction; (void)speed; (void)duration_ms; (void)priority;
}

// ────────────────────────────────────────────────────────────────────────
//  WebServer "控制模式" 钩子：禁用 / 恢复对话
//   enable = true  → 用户在网页按了"控制模式"，要彻底关掉对话
//                     （停 listening + 关 wake word + 停表情音播放）
//   enable = false → 退出控制模式，恢复 wake word
// ────────────────────────────────────────────────────────────────────────
// 控制模式（网页遥控）是否激活。OnControlModeChange 是 extern "C" 自由函数，
//   拿不到 this，所以用文件内静态变量记录，供 IsControlModeActive() 查询。
static bool g_control_mode_active = false;

bool Application::IsControlModeActive() const {
    return g_control_mode_active;
}

extern "C" void OnControlModeChange(bool enable) {
    Application& app = Application::GetInstance();
    auto& audio = app.GetAudioService();
    auto display = Board::GetInstance().GetDisplay();
    g_control_mode_active = enable;
    if (enable) {
        ESP_LOGW("Application", "Control mode ON → disable chat (wake word + listening)");
        // 停当前 listening（如果是 listening 状态）
        app.StopListening();
        // 关 wake word
        audio.EnableWakeWordDetection(false);
        // 关表情音（避免欢迎语之类）
        audio.EnableVoiceProcessing(false);
        // 屏幕：时钟 → 表情画面（遥控时实时变脸，不再是呆板时钟）
        display->ShowClock(false);
        display->SetAnimatedEmotionMode(true);
        display->SetEmotion("happy");
        // ⚠️ WiFi 省电必须切到 PERFORMANCE(WIFI_PS_NONE)：
        //   待机默认是 LOW_POWER(WIFI_PS_MAX_MODEM)，STA 只在 DTIM beacon 醒来收包，
        //   网页每条摇杆报文会被推迟 100~300ms 且抖动 —— 这是遥控"延迟/发飘"的主因，
        //   设备侧处理其实是同步的（httpd 收到就 Drive，无队列）。
        Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    } else {
        ESP_LOGW("Application", "Control mode OFF → re-enable chat");
        // ⚠️ 真正的根因：DeviceStateMachine::TransitionTo() 对"已是目标状态"
        //   直接 return true、不触发 NotifyStateChange()（见 device_state_machine.cc
        //   第 111-114 行）→ HandleStateChangedEvent() 根本不会被调用 →
        //   idle 分支里那句 EnableWakeWordDetection(true) 永远执行不到。
        //   而进控制模式只调 StopListening() + EnableWakeWordDetection(false)，
        //   device_state_ 一直还停在 idle，于是退出时 SetDeviceState(idle) 是空操作。
        //   症状完全对得上：退出后喊不醒；但点一次"唤醒"（idle→listening，真转换）
        //   再点一次"退出"（listening→idle，真转换）就恢复了。
        //   修复：不再依赖状态机"是否真的发生了转换"，这里显式执行 idle 的恢复动作，
        //   与 HandleStateChangedEvent() 的 kDeviceStateIdle 分支保持一致。
        audio.EnableVoiceProcessing(false);     // 待机只跑 wake word，不跑 ASR
        audio.EnableWakeWordDetection(true);    // ← 关键：重新打开唤醒检测
        // 状态机同步回 idle（若控制期间被推到 listening / speaking）
        if (app.GetDeviceState() != kDeviceStateIdle) {
            app.SetDeviceState(kDeviceStateIdle);
        }
        // 屏幕：表情 → 恢复待机时钟
        display->SetAnimatedEmotionMode(false);
        display->SetEmotion("neutral");
        display->ShowClock(true);
        // 退出遥控 → 回到省电档（省电只在"人在开车"时让路）
        Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    }
}

// ────────────────────────────────────────────────────────────────────────
//  WebServer "接线修正" 钩子：保存 swap_lr / inv_l / inv_r 到 NVS
//   motor 自身 invert/swap flag 已由 web_server 直接调弱符号立即生效
//   本函数只负责把同一组值持久化，重启不丢
// ────────────────────────────────────────────────────────────────────────
extern "C" void OnMotorCalibChanged(bool swap_lr, bool inv_l, bool inv_r) {
    // 持久化到 m_* 键（motor_controller 专用，与 4 象限配置完全独立）
    //   motor 自身的 flag 已由 web_server 直接调 SetMotor* 弱符号立即生效
    Settings settings("motor_config", true);
    settings.SetBool("m_swap", swap_lr);
    settings.SetBool("m_inv_l", inv_l);
    settings.SetBool("m_inv_r", inv_r);
    ESP_LOGW("Application", "Motor calib persisted: m_swap=%d m_inv_l=%d m_inv_r=%d", swap_lr, inv_l, inv_r);
}

// ──────────────────────────────────────────────────────────────────────
extern "C" int GetGlobalMaxSpeedPct() {
    return Application::GetInstance().GetGlobalMaxSpeedPercent();
}

extern "C" void OnGlobalMaxSpeedChanged(int pct) __attribute__((weak));

extern "C" void SetGlobalMaxSpeedPct(int pct) {
    Application::GetInstance().SetGlobalMaxSpeedPercent(pct);
}

// 全局速度上限（网页「🐢 速度」滑条）—— 写 NVS，断电保持
void Application::SetGlobalMaxSpeedPercent(int pct) {
    if (pct < 30) pct = 30;
    if (pct > 100) pct = 100;
    // 值没变就别写 NVS：网页滑条拖动时前端已做防抖，但页面重连/多标签
    //   仍可能重复下发同一个值，而每次 nvs_commit 都是一次 flash 操作
    //   （擦写期间整个核停顿）—— 遥控进行中撞上就是一次明显的卡顿。
    if (pct == motor_action_config_.max_speed_percent) return;
    motor_action_config_.max_speed_percent = pct;
    // 同步给电机层（汇流点限速），这样连探索模式的硬编码动作也受控
    if (OnGlobalMaxSpeedChanged) OnGlobalMaxSpeedChanged(pct);
    Settings settings("motor_config", true);
    settings.SetInt("max_spd", pct);
    ESP_LOGI(TAG, "全局速度上限设为 %d%%（已写入 NVS）", pct);
}

void Application::LoadMotorActionConfig() {
    Settings settings("motor_config", true);

    // 同步到 motor 自身的 invert/swap flag（弱符号 — 文件顶部声明）

    motor_action_config_.forward_duration_ms = settings.GetInt("forward_ms", 5000);
    motor_action_config_.backward_duration_ms = settings.GetInt("backward_ms", 5000);
    motor_action_config_.left_turn_duration_ms = settings.GetInt("left_turn_ms", 600);
    motor_action_config_.right_turn_duration_ms = settings.GetInt("right_turn_ms", 600);
    motor_action_config_.spin_duration_ms = settings.GetInt("spin_ms", 2500);
    motor_action_config_.wiggle_duration_ms = settings.GetInt("wiggle_ms", 600);
    motor_action_config_.dance_duration_ms = settings.GetInt("dance_ms", 1500);
    motor_action_config_.quick_forward_duration_ms = settings.GetInt("quick_fwd_ms", 5000);
    motor_action_config_.quick_backward_duration_ms = settings.GetInt("quick_bwd_ms", 5000);
    motor_action_config_.default_speed_percent = settings.GetInt("def_speed_pct", 100);
    motor_action_config_.max_speed_percent = settings.GetInt("max_spd", 100);
    // ⚠️ 从 NVS 直接恢复出来的值**不会**经过 SetGlobalMaxSpeedPercent()，
    //   于是电机层（ApplyTarget 汇流点）仍是默认 100% —— 开机后到用户第一次
    //   拖滑条之前，限速形同不存在。这里补一次同步。
    //   此时 Application 已构造完成，回调是安全的（board 初始化阶段不行，
    //   那里调 GetGlobalMaxSpeedPct() 会循环依赖卡死启动）。
    if (OnGlobalMaxSpeedChanged) {
        OnGlobalMaxSpeedChanged(motor_action_config_.max_speed_percent);
    }
    // 打印实际生效的全局速度上限（NVS 里持久化的值）。
    //   ⚠️ 这是排查"动作怎么这么慢"的第一手信息：滑块值是从 NVS 恢复的，
    //     上一轮拖到 30% 后断电也还在 30%，所有动作（含语音"前进"）都会被
    //     乘上它。看到这里不是 100 就说明滑条位置低，不是代码问题。

    motor_action_config_.swap_lr = settings.GetBool("swap_lr", false);
    motor_action_config_.invert_left = settings.GetBool("inv_l", false);
    motor_action_config_.invert_right = settings.GetBool("inv_r", false);

    // 电机自身接线修正（网页"接线修正"面板写入的 m_* 键）
    //   注意：这是独立于上面 swap_lr/inv_l/inv_r 的一套配置！
    //   上面那套只作用于 Application 4 象限路径（direction=1右转/2后退/3左转/4前进）；
    //   m_* 这套只作用于 motor_controller（web 按钮/摇杆/MCP/表情动作）。
    //   两套语义不同（4 象限的"1"是右转，motor 的"1"是前进），绝不能互相同步！
    bool m_swap  = settings.GetBool("m_swap", false);
    bool m_inv_l = settings.GetBool("m_inv_l", false);
    bool m_inv_r = settings.GetBool("m_inv_r", false);
    if (SetMotorInvertLeft)  SetMotorInvertLeft(m_inv_l);
    if (SetMotorInvertRight) SetMotorInvertRight(m_inv_r);
    if (SetMotorSwapLr)      SetMotorSwapLr(m_swap);
    ESP_LOGI(TAG, "  电机接线修正(m_*): swap=%d inv_l=%d inv_r=%d", m_swap, m_inv_l, m_inv_r);

    ESP_LOGI(TAG, "加载电机动作配置:");
    ESP_LOGI(TAG, "  前进时间: %d ms", motor_action_config_.forward_duration_ms);
    ESP_LOGI(TAG, "  后退时间: %d ms", motor_action_config_.backward_duration_ms);
    ESP_LOGI(TAG, "  左转时间: %d ms", motor_action_config_.left_turn_duration_ms);
    ESP_LOGI(TAG, "  右转时间: %d ms", motor_action_config_.right_turn_duration_ms);
    ESP_LOGI(TAG, "  转圈时间: %d ms", motor_action_config_.spin_duration_ms);
    ESP_LOGI(TAG, "  摆动时间: %d ms", motor_action_config_.wiggle_duration_ms);
    ESP_LOGI(TAG, "  跳舞时间: %d ms", motor_action_config_.dance_duration_ms);
    ESP_LOGI(TAG, "  快速前进时间: %d ms", motor_action_config_.quick_forward_duration_ms);
    ESP_LOGI(TAG, "  快速后退时间: %d ms", motor_action_config_.quick_backward_duration_ms);
    ESP_LOGI(TAG, "  默认速度: %d%%", motor_action_config_.default_speed_percent);
    // ⚠️ 滑块值从 NVS 持久化恢复：上一轮拖到 30% 后断电也还在 30%，
    //   所有动作（含语音"前进"、探索、跳舞）都会被乘上它。
    //   这里打印出来 —— 看到不是 100 就说明是滑条位置低，不是代码问题。
    ESP_LOGW(TAG, "  全局速度上限(滑条): %d%%", motor_action_config_.max_speed_percent);
    ESP_LOGI(TAG, "  接线修正: swap_lr=%d invert_left=%d invert_right=%d",
             motor_action_config_.swap_lr, motor_action_config_.invert_left, motor_action_config_.invert_right);
}

void Application::SaveMotorActionConfig() {
    Settings settings("motor_config", true);

    settings.SetInt("forward_ms", motor_action_config_.forward_duration_ms);
    settings.SetInt("backward_ms", motor_action_config_.backward_duration_ms);
    settings.SetInt("left_turn_ms", motor_action_config_.left_turn_duration_ms);
    settings.SetInt("right_turn_ms", motor_action_config_.right_turn_duration_ms);
    settings.SetInt("spin_ms", motor_action_config_.spin_duration_ms);
    settings.SetInt("wiggle_ms", motor_action_config_.wiggle_duration_ms);
    settings.SetInt("dance_ms", motor_action_config_.dance_duration_ms);
    settings.SetInt("quick_fwd_ms", motor_action_config_.quick_forward_duration_ms);
    settings.SetInt("quick_bwd_ms", motor_action_config_.quick_backward_duration_ms);
    settings.SetInt("def_speed_pct", motor_action_config_.default_speed_percent);
    settings.SetInt("max_spd", motor_action_config_.max_speed_percent);
    settings.SetBool("swap_lr", motor_action_config_.swap_lr);
    settings.SetBool("inv_l", motor_action_config_.invert_left);
    settings.SetBool("inv_r", motor_action_config_.invert_right);

    ESP_LOGI(TAG, "保存电机动作配置:");
    ESP_LOGI(TAG, "  前进时间: %d ms", motor_action_config_.forward_duration_ms);
    ESP_LOGI(TAG, "  后退时间: %d ms", motor_action_config_.backward_duration_ms);
    ESP_LOGI(TAG, "  左转时间: %d ms", motor_action_config_.left_turn_duration_ms);
    ESP_LOGI(TAG, "  右转时间: %d ms", motor_action_config_.right_turn_duration_ms);
    ESP_LOGI(TAG, "  转圈时间: %d ms", motor_action_config_.spin_duration_ms);
    ESP_LOGI(TAG, "  摆动时间: %d ms", motor_action_config_.wiggle_duration_ms);
    ESP_LOGI(TAG, "  跳舞时间: %d ms", motor_action_config_.dance_duration_ms);
    ESP_LOGI(TAG, "  快速前进时间: %d ms", motor_action_config_.quick_forward_duration_ms);
    ESP_LOGI(TAG, "  快速后退时间: %d ms", motor_action_config_.quick_backward_duration_ms);
    ESP_LOGI(TAG, "  默认速度: %d%%", motor_action_config_.default_speed_percent);
    ESP_LOGI(TAG, "  接线修正: swap_lr=%d invert_left=%d invert_right=%d",
             motor_action_config_.swap_lr, motor_action_config_.invert_left, motor_action_config_.invert_right);
}

void Application::SetMotorActionConfig(const MotorActionConfig& config) {
    motor_action_config_ = config;
    SaveMotorActionConfig();
}


