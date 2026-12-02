#include "web_server.h"
#include "board.h"
#include "display.h"
#include "settings.h"

// 日志 tag：放在文件最前面，因为下面紧跟着的 /api/chat_mode handler 就要用它
static const char *TAG = "WebServer";
#include <esp_log.h>
#include <cstring>
#include <cJSON.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <algorithm>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/sockets.h>
#include <stdlib.h>

// Forward declarations for motor control functions
extern "C" void HandleMotorActionForApplication(int direction, int speed, int duration_ms, int priority);
extern "C" void HandleMotorActionForEmotion(const char* emotion);
extern "C" void HandleMotorActionForDance(uint8_t speed_percent);
// 全局速度上限（网页「🐢 速度」滑条）：NVS 持久化，断电保持；作用于语音 / MCP 动作
extern "C" void SetGlobalMaxSpeedPct(int pct);
extern "C" int  GetGlobalMaxSpeedPct();


// ──────────────────────────────────────────────────────────────────────
//  /api/max_speed
//    GET  → 返回当前全局速度上限 {"pct":80}
//    POST → 设置（body: {"pct":80} 或纯数字），写入 NVS，断电保持
//   原来「🐢 速度」滑条的值只存在浏览器 localStorage（纯前端乘数），
//   既不下发给设备、也管不到语音动作；现在设备端也存一份，
//   MCP / 语音动作下发前会乘这个系数。
// ──────────────────────────────────────────────────────────────────────
esp_err_t WebServer::api_max_speed_handler(httpd_req_t *req) {
    if (req->method == HTTP_GET) {
        char buf[48];
        snprintf(buf, sizeof(buf), "{\"pct\":%d}", GetGlobalMaxSpeedPct());
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    char content[128];
    int ret = httpd_req_recv(req, content, sizeof(content) - 1);
    if (ret <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
        return ESP_FAIL;
    }
    content[ret] = '\0';

    int pct = -1;
    cJSON* root = cJSON_Parse(content);
    if (root) {
        cJSON* item = cJSON_GetObjectItem(root, "pct");
        if (cJSON_IsNumber(item)) pct = item->valueint;
        cJSON_Delete(root);
    }
    if (pct < 0) pct = atoi(content);      // 兼容纯数字 body
if (pct < 30)  pct = 30;
    if (pct > 100) pct = 100;

    SetGlobalMaxSpeedPct(pct);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"status\":\"ok\"}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

// ──────────────────────────────────────────────────────────────────────
//  /api/chat_mode —— 屏幕显示模式
//    GET  → {"text":0|1}（0=表情/时钟，1=对话文字滚动播放）
//    POST → {"text":0|1}，立即生效 + 写 NVS 断电保持
//   ⚠️ 这里直接调 Board::GetInstance().GetDisplay()：Display 基类给了默认空实现，
//      所以换任意板型（没有 OledDisplay）都只是"点了没反应"，不会链接失败。
//   ⚠️ 不做会话校验：这个开关不碰电机，锁屏状态下也能切（用户可能正对着屏幕）。
// ──────────────────────────────────────────────────────────────────────
esp_err_t WebServer::api_chat_mode_handler(httpd_req_t *req) {
    if (req->method == HTTP_GET) {
        Settings s("ui", false);
        int text = s.GetInt("chat_text", 0) ? 1 : 0;
        char buf[48];
        snprintf(buf, sizeof(buf), "{\"text\":%d}", text);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
return ESP_OK;
    }

    char content[128];
    int ret = httpd_req_recv(req, content, sizeof(content) - 1);
    if (ret <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
        return ESP_FAIL;
    }
    content[ret] = '\0';

    int text = 0;
    bool parsed = false;
    cJSON* root = cJSON_Parse(content);
    if (root) {
        cJSON* item = cJSON_GetObjectItem(root, "text");
        if (cJSON_IsNumber(item)) { text = item->valueint ? 1 : 0; parsed = true; }
        cJSON_Delete(root);
    }
    if (!parsed) text = atoi(content) ? 1 : 0;      // 兼容纯数字 body

    if (auto display = Board::GetInstance().GetDisplay()) {
        display->SetChatTextMode(text != 0);
    }
    Settings s("ui", true);      // dirty=true：立刻落 NVS
    s.SetInt("chat_text", text);

    ESP_LOGI(TAG, "display mode -> %s", text ? "chat text" : "emotion/clock");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"status\":\"ok\"}", HTTPD_RESP_USE_STRLEN);
return ESP_OK;
}

// 开机恢复：web server 起来时把 NVS 里的模式贴回屏幕
void WebServer::ApplySavedChatDisplayMode() {
    Settings s("ui", false);
    const bool text = s.GetInt("chat_text", 0) != 0;
    if (auto display = Board::GetInstance().GetDisplay()) {
        display->SetChatTextMode(text);
    }
    if (text) ESP_LOGI(TAG, "display mode restored: chat text");
}

// 弱符号（板子实现，web 层调用）—— 必须 extern "C" 且放在命名空间作用域：
//   board (compact_wifi_board.cc) 里的定义都是 extern "C"，
//   函数体内写 extern "C" 不符合 C++ 标准，且不带 extern "C" 的声明
//   会因 C++ name mangling 对不上链接符号 → 弱符号永远解析为 null → 功能失效
extern "C" {
void HandleBoardSteerControl(int steer, int throttle) __attribute__((weak));
bool GetMotorSwapLr() __attribute__((weak));
bool GetMotorInvertLeft() __attribute__((weak));
bool GetMotorInvertRight() __attribute__((weak));
void OnControlModeChange(bool enable) __attribute__((weak));
void SetMotorInvertLeft(bool v) __attribute__((weak));
void SetMotorInvertRight(bool v) __attribute__((weak));
void SetMotorSwapLr(bool v) __attribute__((weak));
void OnMotorCalibChanged(bool swap_lr, bool inv_l, bool inv_r) __attribute__((weak));
void HandleMotorExecuteByEnum(int motor_action, int speed, int duration_ms) __attribute__((weak));
// 切换对话（与板载 BOOT 键同语义：唤醒/打断/退出聆听）
//   由 web 端 {t:"interrupt"} 消息触发，封装到 Application::ToggleChatState()
//   走 MAIN_EVENT_TOGGLE_CHAT 事件组异步处理，不阻塞 httpd 任务
void HandleBoardToggleChat() __attribute__((weak));
// 距离保护（防碰撞/防跌落，VL53L0X）阈值读写：板级实现，其它板型没有 → 弱符号为空
//   OnDistanceGuardConfig(obstacle_mm, fall_mm)  ← 网页"距离保护"面板保存时调用
//   GetDistanceGuardStatusJson()                 ← 返回当前阈值 + 实时读数（JSON）
void OnDistanceGuardConfig(int obstacle_mm, int fall_mm) __attribute__((weak));
const char* GetDistanceGuardStatusJson() __attribute__((weak));
}

WebServer::WebServer()
    : server_handle_(nullptr),
      session_mutex_(xSemaphoreCreateMutex()),
      ws_clients_mutex_(xSemaphoreCreateMutex()),
      state_cache_mutex_(xSemaphoreCreateMutex()) {
}

WebServer::~WebServer() {
    Stop();
    if (session_mutex_)     vSemaphoreDelete(session_mutex_);
if (ws_clients_mutex_)  vSemaphoreDelete(ws_clients_mutex_);
    if (state_cache_mutex_) vSemaphoreDelete(state_cache_mutex_);
}

bool WebServer::Start(int port) {
    ESP_LOGI(TAG, "Starting web server on port %d", port);

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = port;
    config.max_uri_handlers = 18;  // 已注册 15 个处理器（含 /api/chat_mode 的 GET/POST），余量留给扩展
    // 增加超时设置以更好地处理频繁请求
    config.recv_wait_timeout = 5;  // 接收超时5秒
    config.send_wait_timeout = 5;  // 发送超时5秒
    config.max_resp_headers = 8;   // 减少响应头数量

    if (httpd_start(&server_handle_, &config) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server");
        return false;
    }

    // 抑制 httpd 的"客户端断连"警告日志（防止刷屏饿死唤醒任务）
    //   ─── 为什么要这么做 ──────────────────────────────────────
    //   ESP-IDF 内部 httpd_txrx 在客户端断开时会打 W 级日志：
    //     httpd_sock_err: error in recv : 104   (ECONNRESET)
    //     httpd_sock_err: error in recv : 128   (ENOTCONN)
    //   客户端关标签页、手机锁屏、WiFi 抖动都会触发，实测能刷到每秒几十条。
//   这些断连本身无害（httpd 会自行清理 fd），但每条都要格式化字符串
    //   + 走 115200 波特率串口（很慢）→ 单核 C3 上 httpd 任务会占满 CPU，
    //   唤醒词检测任务抢不到时间片、音频采样丢帧 →
    //   最终表现就是"待机一会后喊小智没反应"这种偶发失效。
    //   只压到 E 级：真实的 httpd 故障（如 httpd_start 失败）仍会打出来。
    esp_log_level_set("httpd_txrx", ESP_LOG_ERROR);

    // 注册URI处理器
    httpd_uri_t index_uri = {
        .uri       = "/",
        .method    = HTTP_GET,
        .handler   = index_get_handler,
        .user_ctx  = this
    };
    httpd_register_uri_handler(server_handle_, &index_uri);

    httpd_uri_t control_uri = {
        .uri       = "/control",
        .method    = HTTP_POST,
        .handler   = control_post_handler,
        .user_ctx  = this
    };
    httpd_register_uri_handler(server_handle_, &control_uri);

    httpd_uri_t api_control_uri = {
        .uri       = "/api/control",
        .method    = HTTP_POST,
        .handler   = api_control_handler,
        .user_ctx  = this
    };
    httpd_register_uri_handler(server_handle_, &api_control_uri);

    httpd_uri_t api_motor_action_uri = {
.uri       = "/api/motor/action",
        .method    = HTTP_POST,
        .handler   = api_motor_action_handler,
        .user_ctx  = this
    };
    httpd_register_uri_handler(server_handle_, &api_motor_action_uri);

    httpd_uri_t api_motor_calib_uri = {
        .uri       = "/api/motor_calib",
        .method    = HTTP_GET,
        .handler   = api_motor_calib_get_handler,
        .user_ctx  = this
    };
    httpd_register_uri_handler(server_handle_, &api_motor_calib_uri);

    httpd_uri_t debug_uri = {
        .uri       = "/api/debug/motor_test",
        .method    = HTTP_POST,
        .handler   = debug_motor_test_handler,
        .user_ctx  = this
    };
    httpd_register_uri_handler(server_handle_, &debug_uri);

    // 全局速度上限（网页「🐢 速度」滑条）：GET 读当前值 / POST 写入 NVS
    httpd_uri_t api_max_speed_get_uri = {
        .uri       = "/api/max_speed",
        .method    = HTTP_GET,
        .handler   = api_max_speed_handler,
        .user_ctx  = this
    };
    httpd_register_uri_handler(server_handle_, &api_max_speed_get_uri);
httpd_uri_t api_max_speed_post_uri = {
        .uri       = "/api/max_speed",
        .method    = HTTP_POST,
        .handler   = api_max_speed_handler,
        .user_ctx  = this
    };
    httpd_register_uri_handler(server_handle_, &api_max_speed_post_uri);

    // 屏幕显示模式（控制页「🖥 屏幕」）：GET 读当前值 / POST 写入 NVS
    httpd_uri_t api_chat_mode_get_uri = {
        .uri       = "/api/chat_mode",
        .method    = HTTP_GET,
        .handler   = api_chat_mode_handler,
        .user_ctx  = this
    };
    httpd_register_uri_handler(server_handle_, &api_chat_mode_get_uri);

    httpd_uri_t api_chat_mode_post_uri = {
        .uri       = "/api/chat_mode",
        .method    = HTTP_POST,
        .handler   = api_chat_mode_handler,
        .user_ctx  = this
    };
    httpd_register_uri_handler(server_handle_, &api_chat_mode_post_uri);

    // 把上次保存的显示模式贴回屏幕（断电保持）
    ApplySavedChatDisplayMode();

    // 注册配置页面处理器
    httpd_uri_t config_uri = {
        .uri       = "/config",
        .method    = HTTP_GET,
.handler   = config_get_handler,
        .user_ctx  = this
    };
    httpd_register_uri_handler(server_handle_, &config_uri);

    httpd_uri_t config_post_uri = {
        .uri       = "/config",
        .method    = HTTP_POST,
        .handler   = config_post_handler,
        .user_ctx  = this
    };
    httpd_register_uri_handler(server_handle_, &config_post_uri);

    httpd_uri_t api_config_get_uri = {
        .uri       = "/api/config",
        .method    = HTTP_GET,
        .handler   = api_config_get_handler,
        .user_ctx  = this
    };
    httpd_register_uri_handler(server_handle_, &api_config_get_uri);

    httpd_uri_t api_config_post_uri = {
        .uri       = "/api/config",
        .method    = HTTP_POST,
        .handler   = api_config_post_handler,
        .user_ctx  = this
    };
    httpd_register_uri_handler(server_handle_, &api_config_post_uri);

    // 壁纸/待机界面 API 已移除（控制页 UI 删了，对应 API 没人调了）

    // ── WebSocket 端点 ──
    //   浏览器长连接这里，服务器主动推 state。
    //   替代旧的 100ms 轮询 /api/status，把 httpd 任务负载从 10 req/s 降到 0（无变化时不收发任何东西）
httpd_uri_t ws_uri = {
        .uri       = "/ws",
        .method    = HTTP_GET,
        .handler   = ws_handler,
        .user_ctx  = this,
        .is_websocket = true,  // 关键：开启 httpd 内置 WebSocket 握手和帧解析
    };
    httpd_register_uri_handler(server_handle_, &ws_uri);

    ESP_LOGI(TAG, "Web server started (http + ws)");
    return true;
}

void WebServer::Stop() {
    // 关闭 session 计时器 + 清空 WS 客户端列表
    CancelSessionTimer();
    if (ws_clients_mutex_) {
        xSemaphoreTake(ws_clients_mutex_, portMAX_DELAY);
        ws_clients_.clear();
        xSemaphoreGive(ws_clients_mutex_);
    }
    session_active_ = false;

    if (server_handle_) {
        httpd_stop(server_handle_);
        server_handle_ = nullptr;
        ESP_LOGI(TAG, "Web server stopped");
    }
}

void WebServer::SetMotorControlCallback(std::function<void(int direction, int speed)> callback) {
    motor_control_callback_ = callback;
}

void WebServer::InvokeMotorControl(int direction, int speed) {
    if (motor_control_callback_) {
motor_control_callback_(direction, speed);
    }
}

void WebServer::SetSteerCallback(std::function<void(int steer, int throttle)> callback) {
    steer_callback_ = callback;
}

void WebServer::InvokeSteer(int steer, int throttle) {
    if (steer_callback_) {
        steer_callback_(steer, throttle);
    } else {
        // Fallback: 调 weak 符号，让板子自己实现
        // 弱符号：板子实现这两个参数（steer, throttle）的差速逻辑
        // 不强制 board 实现，由 IDF 默认 weak 0 容忍
        if (HandleBoardSteerControl) {
            HandleBoardSteerControl(steer, throttle);
        }
    }
}

void WebServer::InvokeToggleChat() {
    // 与板载 BOOT 键同路径。弱符号在 compact_wifi_board.cc 实现，
    // 调 Application::GetInstance().ToggleChatState() → MAIN_EVENT_TOGGLE_CHAT
    // （事件组异步派发，不阻塞 httpd 任务，唤醒/打断零延迟感知）
    if (HandleBoardToggleChat) {
        HandleBoardToggleChat();
    } else {
        ESP_LOGW(TAG, "HandleBoardToggleChat weak symbol not implemented on this board");
    }
}

void WebServer::SetMotorActionConfigCallback(std::function<MotorActionConfig()> get_callback,
std::function<void(const MotorActionConfig&)> set_callback) {
    get_motor_config_callback_ = get_callback;
    set_motor_config_callback_ = set_callback;
}

void WebServer::SetEmotionCallback(std::function<void(const char* emotion)> callback) {
    emotion_callback_ = callback;
}

void WebServer::SetEmotion(const char* emotion) {
    if (emotion_callback_) {
        emotion_callback_(emotion);
    }
}

esp_err_t WebServer::index_get_handler(httpd_req_t *req) {
    WebServer* server = (WebServer*)req->user_ctx;

    // 设置CORS头
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");
    // 固件升级后浏览器必须拿新页面（否则旧 JS 缓存导致"控制不了"）
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, max-age=0");

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, server->get_html_page(), HTTPD_RESP_USE_STRLEN);
return ESP_OK;
}

esp_err_t WebServer::control_post_handler(httpd_req_t *req) {
    WebServer* server = (WebServer*)req->user_ctx;

    // 设置CORS头
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");

    // 会话检查：5 分钟窗口外禁用控制
    bool active = false;
    if (check_session_active(req, &active) != ESP_OK) return ESP_FAIL;
    if (!active) {
        // 已经在 check_session_active 里发过 503
        return ESP_FAIL;
    }

    char content[100];
    // ⚠️ 留 1 字节给终止符（-1），收完手动补 '\0'：
    //    httpd_req_recv 不保证以 '\0' 结尾，而下游 parse_simple_control_command()
    //    会对数据做 strdup()；未终止的缓冲区会让 strdup 一路向后读，直到偶然
    //    碰到 0 字节 —— 越界读到栈上其他内容，解析出垃圾字段值。
    int ret = httpd_req_recv(req, content, sizeof(content) - 1);
    if (ret <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No content");
        return ESP_FAIL;
}
    content[ret] = '\0';

    int direction, speed, steer = 0, throttle = 0;
    bool has_steer = server->parse_simple_control_command(content, direction, speed, &steer, &throttle);

    // 如果有 steer/throttle 字段，优先走差速回调（双电机 C3 板用）
    if (has_steer) {
        server->InvokeSteer(steer, throttle);
    } else {
        // 否则走旧 0~4 离散方向回调（4 电机/3 电机/单电机板用）
        server->InvokeMotorControl(direction, speed);
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"status\":\"ok\"}", HTTPD_RESP_USE_STRLEN);

    return ESP_OK;
}

esp_err_t WebServer::api_control_handler(httpd_req_t *req) {
    WebServer* server = (WebServer*)req->user_ctx;

    // 设置CORS头
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");

    // 会话检查
    bool active = false;
    if (check_session_active(req, &active) != ESP_OK) return ESP_FAIL;
if (!active) return ESP_FAIL;

    char content[200];
    // 同上：留 1 字节 + 手动补终止符，下游 cJSON_Parse 依赖 C 字符串
    int ret = httpd_req_recv(req, content, sizeof(content) - 1);
    if (ret <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No content");
        return ESP_FAIL;
    }
    content[ret] = '\0';

    // 解析JSON数据
    cJSON *root = cJSON_Parse(content);
    if (root == NULL) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }

    cJSON* jdir = cJSON_GetObjectItem(root, "direction");
    cJSON* jspd = cJSON_GetObjectItem(root, "speed");
    int direction = cJSON_IsNumber(jdir) ? jdir->valueint : 0;
    int speed = cJSON_IsNumber(jspd) ? jspd->valueint : 0;

    cJSON_Delete(root);

    // 调用电机控制回调（通过公共封装）
    server->InvokeMotorControl(direction, speed);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"status\":\"ok\"}", HTTPD_RESP_USE_STRLEN);

    return ESP_OK;
}

// Simple struct passed to the stop task
struct debug_stop_param_t {
    WebServer* server;
    int duration_ms;
};

static void debug_stop_task(void* arg) {
    debug_stop_param_t* p = static_cast<debug_stop_param_t*>(arg);
    if (!p) vTaskDelete(NULL);
    vTaskDelay(pdMS_TO_TICKS(p->duration_ms));
    if (p->server) {
        p->server->InvokeMotorControl(0, 0); // stop via public wrapper
    }
    free(p);
    vTaskDelete(NULL);
}

esp_err_t WebServer::debug_motor_test_handler(httpd_req_t *req) {
    WebServer* server = (WebServer*)req->user_ctx;

    // 设置CORS头
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");

    // debug 接口忽略 session（开发用）
    char content[256];
    // 同上：留 1 字节 + 手动补终止符，下游 cJSON_Parse 依赖 C 字符串
    int ret = httpd_req_recv(req, content, sizeof(content) - 1);
    if (ret <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No content");
return ESP_FAIL;
    }
    content[ret] = '\0';

    cJSON *root = cJSON_Parse(content);
    int direction = 4;
    int speed = 80;
    int duration = 1000;
    if (root) {
        cJSON* jdir = cJSON_GetObjectItem(root, "direction");
        cJSON* jspd = cJSON_GetObjectItem(root, "speed");
        cJSON* jdur = cJSON_GetObjectItem(root, "duration");
        if (cJSON_IsNumber(jdir)) direction = jdir->valueint;
        if (cJSON_IsNumber(jspd)) speed = jspd->valueint;
        if (cJSON_IsNumber(jdur)) duration = jdur->valueint;
        cJSON_Delete(root);
    }

    if (server) {
        server->InvokeMotorControl(direction, speed);
        // spawn a short-lived task to stop after duration ms
        debug_stop_param_t* p = (debug_stop_param_t*)malloc(sizeof(debug_stop_param_t));
        if (p) {
            p->server = server;
            p->duration_ms = duration;
            BaseType_t rc = xTaskCreate(debug_stop_task, "dbg_stop", 2048, p, tskIDLE_PRIORITY + 1, NULL);
            if (rc != pdPASS) {
free(p);
            }
        }
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"status\":\"ok\"}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

esp_err_t WebServer::api_motor_action_handler(httpd_req_t *req) {
    WebServer* server = (WebServer*)req->user_ctx;

    // 设置CORS头
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");

    // 会话检查
    bool active = false;
    if (check_session_active(req, &active) != ESP_OK) return ESP_FAIL;
    if (!active) return ESP_FAIL;

    char content[256];
    // 同上：留 1 字节 + 手动补终止符，下游 cJSON_Parse 依赖 C 字符串
    int ret = httpd_req_recv(req, content, sizeof(content) - 1);
    if (ret <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No content");
        return ESP_FAIL;
    }
    content[ret] = '\0';

    cJSON *root = cJSON_Parse(content);
if (root == NULL) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }

    cJSON* action_json = cJSON_GetObjectItem(root, "action");
    if (!cJSON_IsString(action_json)) {
        cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing or invalid action parameter");
        return ESP_FAIL;
    }

    std::string action = action_json->valuestring;

    // Get motor configuration for durations
    MotorActionConfig config;
    if (server->get_motor_config_callback_) {
        config = server->get_motor_config_callback_();
    }

    // Call motor action functions directly (simulating MCP tool calls) with configured durations
    try {
        ESP_LOGI(TAG, "网页动作请求: %s", action.c_str());

        if (action == "move_forward") {
            ESP_LOGI(TAG, "执行前进动作 - 速度:%d%%, 持续时间:%d ms", config.default_speed_percent, config.forward_duration_ms);
            HandleMotorActionForApplication(4, config.default_speed_percent, config.forward_duration_ms, 1);
} else if (action == "move_backward") {
            ESP_LOGI(TAG, "执行后退动作 - 速度:%d%%, 持续时间:%d ms", config.default_speed_percent, config.backward_duration_ms);
            HandleMotorActionForApplication(2, config.default_speed_percent, config.backward_duration_ms, 1);
        } else if (action == "spin_around") {
            ESP_LOGI(TAG, "执行转圈动作 - 速度:%d%%, 持续时间:%d ms", config.default_speed_percent, config.spin_duration_ms);
            HandleMotorActionForApplication(3, config.default_speed_percent, config.spin_duration_ms, 1);
        } else if (action == "turn_left") {
            ESP_LOGI(TAG, "执行左转动作 - 速度:%d%%, 持续时间:%d ms", config.default_speed_percent, config.left_turn_duration_ms);
            HandleMotorActionForApplication(3, config.default_speed_percent, config.left_turn_duration_ms, 1);
        } else if (action == "turn_right") {
            ESP_LOGI(TAG, "执行右转动作 - 速度:%d%%, 持续时间:%d ms", config.default_speed_percent, config.right_turn_duration_ms);
            HandleMotorActionForApplication(1, config.default_speed_percent, config.right_turn_duration_ms, 1);
} else if (action == "quick_forward") {
            ESP_LOGI(TAG, "执行快速前进动作 - 速度:%d%%, 持续时间:%d ms", config.default_speed_percent, config.quick_forward_duration_ms);
            HandleMotorActionForApplication(4, config.default_speed_percent, config.quick_forward_duration_ms, 1);
        } else if (action == "quick_backward") {
            ESP_LOGI(TAG, "执行快速后退动作 - 速度:%d%%, 持续时间:%d ms", config.default_speed_percent, config.quick_backward_duration_ms);
            HandleMotorActionForApplication(2, config.default_speed_percent, config.quick_backward_duration_ms, 1);
        } else if (action == "wiggle") {
            ESP_LOGI(TAG, "执行摆动动作 (情感:困惑)");
            server->SetEmotion("confused");
            HandleMotorActionForEmotion("confused");
        } else if (action == "dance") {
            ESP_LOGI(TAG, "执行跳舞动作 - 速度:%d%%", config.default_speed_percent);
            server->SetEmotion("excited");
            HandleMotorActionForDance(config.default_speed_percent);
        } else if (action == "stop") {
ESP_LOGI(TAG, "执行停止动作");
            HandleMotorActionForApplication(0, 0, 0, 2); // stop, high priority
        } else if (action == "wake_up") {
            ESP_LOGI(TAG, "执行唤醒情感动作");
            server->SetEmotion("sleepy");  // 原版特殊动画：困倦效果
            HandleMotorActionForEmotion("wake");
        } else if (action == "happy") {
            ESP_LOGI(TAG, "执行开心情感动作");
            server->SetEmotion("laughing");  // 原版特殊动画：大笑动画
            HandleMotorActionForEmotion("happy");
        } else if (action == "sad") {
            ESP_LOGI(TAG, "执行悲伤情感动作");
            server->SetEmotion("crying");  // 原版特殊动画：哭泣动画
            HandleMotorActionForEmotion("sad");
        } else if (action == "thinking") {
            ESP_LOGI(TAG, "执行思考情感动作");
            server->SetEmotion("thinking");  // 原版特殊动画：思考动画
            HandleMotorActionForEmotion("thinking");
        } else if (action == "listening") {
            ESP_LOGI(TAG, "执行倾听情感动作");
            server->SetEmotion("wink");  // 原版特殊动画：眨眼动画
HandleMotorActionForEmotion("listening");
        } else if (action == "speaking") {
            ESP_LOGI(TAG, "执行说话情感动作");
            server->SetEmotion("funny");  // 原版特殊动画：搞笑动画
            HandleMotorActionForEmotion("speaking");
        } else if (action == "excited") {
            ESP_LOGI(TAG, "执行兴奋情感动作");
            server->SetEmotion("shocked");  // 原版特殊动画：震惊动画
            HandleMotorActionForEmotion("excited");
        } else if (action == "loving") {
            ESP_LOGI(TAG, "执行爱慕情感动作");
            server->SetEmotion("kissy");  // 原版特殊动画：亲吻动画
            HandleMotorActionForEmotion("loving");
        } else if (action == "angry") {
            ESP_LOGI(TAG, "执行生气情感动作");
            server->SetEmotion("angry");  // 基础表情（生气）
            HandleMotorActionForEmotion("angry");
        } else if (action == "surprised") {
            ESP_LOGI(TAG, "执行惊讶情感动作");
            server->SetEmotion("surprised");  // 基础表情（惊讶）
            HandleMotorActionForEmotion("surprised");
} else if (action == "confused") {
            ESP_LOGI(TAG, "执行困惑情感动作");
            server->SetEmotion("confused");  // 原版特殊动画：困惑动画
            HandleMotorActionForEmotion("confused");
        } else {
            cJSON_Delete(root);
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Unknown action");
            return ESP_FAIL;
        }
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "Failed to execute motor action %s: %s", action.c_str(), e.what());
        cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to execute action");
        return ESP_FAIL;
    }

    cJSON_Delete(root);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"status\":\"ok\"}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

// GET /api/motor_calib → 返回当前 motor 自身的 swap_lr/inv_l/inv_r
//   不需要解锁（任何时候都能读，包括用于排查接线问题）
esp_err_t WebServer::api_motor_calib_get_handler(httpd_req_t *req) {
    bool swap = GetMotorSwapLr     ? GetMotorSwapLr()     : false;
bool invL = GetMotorInvertLeft ? GetMotorInvertLeft() : false;
    bool invR = GetMotorInvertRight? GetMotorInvertRight(): false;
    char json[128];
    snprintf(json, sizeof(json),
        "{\"swap_lr\":%s,\"inv_l\":%s,\"inv_r\":%s}",
        swap ? "true" : "false", invL ? "true" : "false", invR ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

// ---------------------------------------------------------------- 控制命令解析

bool WebServer::parse_simple_control_command(const char* data, int& direction, int& speed, int* steer_out, int* throttle_out) {
    // 简单解析格式：direction=X,speed=Y[,steer=A,throttle=B]
    // 后两个参数可选：差速转向模式（用于双电机 C3 板）
    char* str = strdup(data);
    char* token = strtok(str, ",");

    direction = 0;
    speed = 0;
    if (steer_out)    *steer_out    = 0;
    if (throttle_out) *throttle_out = 0;
    bool has_steer_mode = false;
while (token != NULL) {
        if (strstr(token, "direction=")) {
            direction = atoi(token + 10);
        } else if (strstr(token, "speed=")) {
            speed = atoi(token + 6);
        } else if (strstr(token, "steer=") && steer_out) {
            *steer_out = atoi(token + 6);
            has_steer_mode = true;
        } else if (strstr(token, "throttle=") && throttle_out) {
            *throttle_out = atoi(token + 9);
        }
        token = strtok(NULL, ",");
    }

    free(str);

    // 如果发了 steer/throttle 字段，方向自动由符号决定（前进/后退不再由 direction 表示）
    if (has_steer_mode && throttle_out) {
        // 旧 direction 字段被忽略
        direction = 0;
    }
    return has_steer_mode;
}

const char* WebServer::get_html_page() {
    static const char html_page[] = R"html(
<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<title>小智语音助手</title>
<style>
  * { box-sizing: border-box; -webkit-tap-highlight-color: transparent; }
body {
    font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", sans-serif;
    background: linear-gradient(135deg, #1a1a2e 0%, #16213e 100%);
    color: #e6e6e6; margin: 0; padding: 16px 14px; min-height: 100vh;
    display: flex; flex-direction: column; gap: 14px; align-items: center;
  }
  .card {
    width: 100%; max-width: 520px; background: rgba(255,255,255,0.06);
    border: 1px solid rgba(255,255,255,0.10); border-radius: 16px; padding: 14px 16px;
  }
  .head { display: flex; align-items: center; gap: 10px; font-size: 17px; font-weight: 600; }
  .dot { width: 12px; height: 12px; border-radius: 50%; background: #8a94a6; flex: 0 0 auto; }
  .dot.on   { background: #39d98a; box-shadow: 0 0 10px #39d98a; }
  .dot.busy { background: #ffb020; box-shadow: 0 0 10px #ffb020; }
  .dot.err  { background: #ff4d4f; box-shadow: 0 0 10px #ff4d4f; }
  .host { margin-top: 8px; font-size: 12px; color: #8a94a6; word-break: break-all; }
  #btnChat {
    width: 100%; max-width: 520px; padding: 26px 0; border-radius: 18px; border: none;
font-size: 22px; font-weight: 700; color: #0f1420; cursor: pointer;
    background: linear-gradient(135deg, #7ee7c1, #55c8ff);
    box-shadow: 0 6px 24px rgba(85,200,255,0.35);
  }
  #btnChat:active { transform: scale(0.97); }
  .label { font-size: 13px; color: #8a94a6; margin-bottom: 10px; }
  .faces { display: grid; grid-template-columns: repeat(3, 1fr); gap: 8px; }
  .face {
    padding: 12px 0; border-radius: 12px; border: 1px solid rgba(255,255,255,0.14);
    background: rgba(255,255,255,0.05); color: #e6e6e6; font-size: 14px; cursor: pointer;
  }
  .face:active { background: rgba(255,255,255,0.16); }
  #log {
    font-family: ui-monospace, Menlo, monospace; font-size: 12px; color: #9aa4b2;
    max-height: 180px; overflow-y: auto; white-space: pre-wrap; line-height: 1.5;
  }
</style>
</head>
<body>
  <div class="card">
    <div class="head"><span class="dot" id="dot"></span><span id="stateText">连接中…</span></div>
    <div class="host" id="host"></div>
  </div>

  <button id="btnChat">🎙️ 唤醒 / 打断</button>
<div class="card">
    <div class="label">屏幕表情</div>
    <div class="faces" id="faces"></div>
  </div>

  <div class="card" id="log"></div>

<script>
(function () {
  const $dot = document.getElementById('dot');
  const $state = document.getElementById('stateText');
  const $host = document.getElementById('host');
  const $log = document.getElementById('log');
  $host.textContent = '设备地址 ' + location.host;

  const NAME = {
    idle: '待机', listening: '聆听中', speaking: '说话中',
    connecting: '连接中', error: '离线'
  };
  function log(t) {
    const now = new Date();
    const hh = String(now.getHours()).padStart(2, '0');
    const mm = String(now.getMinutes()).padStart(2, '0');
    const ss = String(now.getSeconds()).padStart(2, '0');
    $log.textContent = '[' + hh + ':' + mm + ':' + ss + '] ' + t + '\n' + $log.textContent;
    if ($log.textContent.length > 4000) $log.textContent = $log.textContent.slice(0, 4000);
  }
  function setState(s) {
    $state.textContent = NAME[s] || s || '未知';
$dot.className = 'dot' + (s === 'listening' || s === 'speaking' ? ' on'
                            : s === 'connecting' ? ' busy'
                            : s === 'error' ? ' err' : '');
  }

  let ws = null, retry = 1000, alive = false;

  function connect() {
    const proto = location.protocol === 'https:' ? 'wss' : 'ws';
    let sock;
    try { sock = new WebSocket(proto + '://' + location.host + '/ws'); }
    catch (e) { setTimeout(connect, retry); return; }
    ws = sock;
    setState('connecting');

    sock.onopen = function () {
      alive = true; retry = 1000;
      log('已连上设备');
    };
    sock.onmessage = function (ev) {
      let m; try { m = JSON.parse(ev.data); } catch (e) { return; }
      if (m.t === 'state') setState(m.s);
    };
    sock.onclose = function () {
      alive = false; setState('error');
      setTimeout(connect, retry);
      retry = Math.min(retry * 1.6, 8000);
    };
  }

  document.getElementById('btnChat').addEventListener('click', function () {
if (!alive) { log('还没连上设备，稍等'); return; }
    ws.send(JSON.stringify({ t: 'interrupt' }));
    log('已发送：唤醒 / 打断');
  });

  const EMOTIONS = [
    ['happy', '🙂 开心'], ['sad', '😔 难过'], ['angry', '😠 生气'],
    ['surprised', '😲 惊讶'], ['thinking', '🤔 思考'], ['excited', '😆 兴奋'],
    ['loving', '😍 喜欢'], ['confused', '🙄 疑惑'], ['neutral', '😶 平静']
  ];
  const $faces = document.getElementById('faces');
  EMOTIONS.forEach(function (pair) {
    const b = document.createElement('button');
    b.className = 'face';
    b.textContent = pair[1];
    b.addEventListener('click', function () {
      if (!alive) { log('还没连上设备，稍等'); return; }
      ws.send(JSON.stringify({ t: 'emotion', e: pair[0] }));
      log('表情 → ' + pair[1]);
    });
    $faces.appendChild(b);
  });

  connect();
})();
</script>
</body>
</html>
)html";

    return html_page;
}


// 配置页面处理器
esp_err_t WebServer::config_get_handler(httpd_req_t *req) {
    WebServer* server = (WebServer*)req->user_ctx;

    // 设置CORS头
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, server->get_config_html_page(), HTTPD_RESP_USE_STRLEN);

    return ESP_OK;
}

// 配置页面POST处理器
esp_err_t WebServer::config_post_handler(httpd_req_t *req) {
    WebServer* server = (WebServer*)req->user_ctx;

    // 设置CORS头
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");

    char content[512];
    int ret = httpd_req_recv(req, content, sizeof(content) - 1);
    if (ret <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No content");
        return ESP_FAIL;
    }
    content[ret] = '\0';  // httpd_req_recv 不保证终止，strtok 依赖 C 字符串

    // 解析表单数据（以当前配置为底，表单缺字段时保留现值）
    MotorActionConfig config;
if (server->get_motor_config_callback_) {
        config = server->get_motor_config_callback_();
    }
    server->parse_config_form_data(content, config);

    // 保存配置
    if (server->set_motor_config_callback_) {
        server->set_motor_config_callback_(config);
        httpd_resp_set_type(req, "text/html");
        httpd_resp_send(req, R"html(<!DOCTYPE html>
<html lang="zh-CN">
<head>
    <meta charset="UTF-8">
    <meta name="viewport" content="width=device-width, initial-scale=1.0">
    <title>配置已保存</title>
    <style>
        body {
            font-family: 'Segoe UI', Tahoma, Geneva, Verdana, sans-serif;
            background: linear-gradient(135deg, #667eea 0%, #764ba2 100%);
            margin: 0;
            padding: 20px;
            min-height: 100vh;
            display: flex;
            justify-content: center;
            align-items: center;
        }

        .container {
            background: rgba(255, 255, 255, 0.95);
            border-radius: 20px;
            padding: 40px;
box-shadow: 0 20px 40px rgba(0,0,0,0.1);
            text-align: center;
            max-width: 500px;
            width: 100%;
        }

        .success-icon {
            font-size: 4em;
            margin-bottom: 20px;
        }

        h1 {
            color: #333;
            margin-bottom: 10px;
            font-size: 2.2em;
        }

        .message {
            color: #666;
            margin-bottom: 30px;
            font-size: 1.1em;
        }

        .buttons {
            display: flex;
            gap: 15px;
            justify-content: center;
            flex-wrap: wrap;
        }

        .btn {
            background: linear-gradient(135deg, #4CAF50, #45a049);
            color: white;
            border: none;
            padding: 12px 24px;
            border-radius: 25px;
            font-size: 16px;
            cursor: pointer;
            text-decoration: none;
            display: inline-block;
            transition: all 0.3s ease;
            box-shadow: 0 4px 15px rgba(76, 175, 80, 0.3);
}

        .btn:hover {
            transform: translateY(-2px);
            box-shadow: 0 6px 20px rgba(76, 175, 80, 0.4);
        }

        .btn.secondary {
            background: linear-gradient(135deg, #2196F3, #1976D2);
        }

        .btn.secondary:hover {
            box-shadow: 0 6px 20px rgba(33, 150, 243, 0.4);
        }

        @media (max-width: 480px) {
            .container {
                padding: 30px 20px;
            }

            .buttons {
                flex-direction: column;
                align-items: center;
            }

            .btn {
                width: 200px;
            }
        }
    </style>
</head>
<body>
    <div class="container">
        <div class="success-icon">✅</div>
        <h1>配置已保存！</h1>
        <div class="message">您的电机动作配置已成功保存到设备中。</div>

        <div class="buttons">
            <a href="/config" class="btn secondary">⚙️ 返回配置页面</a>
            <a href="/" class="btn">🏠 返回遥控器</a>
        </div>
    </div>
</body>
</html>)html", HTTPD_RESP_USE_STRLEN);
    } else {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Configuration callback not set");
    }

    return ESP_OK;
}

// API配置GET处理器
esp_err_t WebServer::api_config_get_handler(httpd_req_t *req) {
    WebServer* server = (WebServer*)req->user_ctx;

    // 设置CORS头
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");

    if (server->get_motor_config_callback_) {
        MotorActionConfig config = server->get_motor_config_callback_();

        cJSON *root = cJSON_CreateObject();
        cJSON_AddNumberToObject(root, "forward_ms", config.forward_duration_ms);
        cJSON_AddNumberToObject(root, "backward_ms", config.backward_duration_ms);
        cJSON_AddNumberToObject(root, "left_turn_ms", config.left_turn_duration_ms);
        cJSON_AddNumberToObject(root, "right_turn_ms", config.right_turn_duration_ms);
cJSON_AddNumberToObject(root, "spin_ms", config.spin_duration_ms);
        cJSON_AddNumberToObject(root, "quick_fwd_ms", config.quick_forward_duration_ms);
        cJSON_AddNumberToObject(root, "quick_bwd_ms", config.quick_backward_duration_ms);
        cJSON_AddNumberToObject(root, "def_speed_pct", config.default_speed_percent);
        cJSON_AddBoolToObject(root, "swap_lr", config.swap_lr);
        cJSON_AddBoolToObject(root, "invert_left", config.invert_left);
        cJSON_AddBoolToObject(root, "invert_right", config.invert_right);

        char *json_str = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);

        if (json_str) {
            httpd_resp_set_type(req, "application/json");
            httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
            cJSON_free(json_str);
        } else {
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to generate JSON");
        }
    } else {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Configuration callback not set");
}

    return ESP_OK;
}

// API配置POST处理器
esp_err_t WebServer::api_config_post_handler(httpd_req_t *req) {
    WebServer* server = (WebServer*)req->user_ctx;

    // 设置CORS头
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");

    char content[512];
    int ret = httpd_req_recv(req, content, sizeof(content) - 1);
    if (ret <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No content");
        return ESP_FAIL;
    }
    content[ret] = '\0';  // httpd_req_recv 不保证终止，cJSON_Parse 依赖 C 字符串

    // 解析JSON数据
    cJSON *root = cJSON_Parse(content);
    if (root == NULL) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }

    // 以当前配置为底：POST 缺哪个字段就保留哪个字段的现值（部分提交安全）
    MotorActionConfig config;
    if (server->get_motor_config_callback_) {
        config = server->get_motor_config_callback_();
}
    auto get_int = [&](const char* key, int& field) {
        cJSON* item = cJSON_GetObjectItem(root, key);
        if (cJSON_IsNumber(item)) field = item->valueint;
    };
    get_int("forward_ms", config.forward_duration_ms);
    get_int("backward_ms", config.backward_duration_ms);
    get_int("left_turn_ms", config.left_turn_duration_ms);
    get_int("right_turn_ms", config.right_turn_duration_ms);
    get_int("spin_ms", config.spin_duration_ms);
    get_int("wiggle_ms", config.wiggle_duration_ms);
    get_int("dance_ms", config.dance_duration_ms);
    get_int("quick_fwd_ms", config.quick_forward_duration_ms);
    get_int("quick_bwd_ms", config.quick_backward_duration_ms);
    get_int("def_speed_pct", config.default_speed_percent);
    // 方向修正开关（缺省保留当前值）
    cJSON* jdir = cJSON_GetObjectItem(root, "swap_lr");
    if (cJSON_IsBool(jdir)) config.swap_lr = cJSON_IsTrue(jdir);
    jdir = cJSON_GetObjectItem(root, "invert_left");
    if (cJSON_IsBool(jdir)) config.invert_left = cJSON_IsTrue(jdir);
jdir = cJSON_GetObjectItem(root, "invert_right");
    if (cJSON_IsBool(jdir)) config.invert_right = cJSON_IsTrue(jdir);

    cJSON_Delete(root);

    // 保存配置
    if (server->set_motor_config_callback_) {
        server->set_motor_config_callback_(config);

        // 在串口中输出保存的配置信息
        ESP_LOGI(TAG, "网页配置已保存:");
        ESP_LOGI(TAG, "  前进时间: %d ms", config.forward_duration_ms);
        ESP_LOGI(TAG, "  后退时间: %d ms", config.backward_duration_ms);
        ESP_LOGI(TAG, "  左转时间: %d ms", config.left_turn_duration_ms);
        ESP_LOGI(TAG, "  右转时间: %d ms", config.right_turn_duration_ms);
        ESP_LOGI(TAG, "  转圈时间: %d ms", config.spin_duration_ms);
        ESP_LOGI(TAG, "  快速前进时间: %d ms", config.quick_forward_duration_ms);
        ESP_LOGI(TAG, "  快速后退时间: %d ms", config.quick_backward_duration_ms);
        ESP_LOGI(TAG, "  默认速度: %d%%", config.default_speed_percent);
        ESP_LOGI(TAG, "  接线修正: swap_lr=%d invert_left=%d invert_right=%d",
                 config.swap_lr, config.invert_left, config.invert_right);
httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"status\":\"success\"}", HTTPD_RESP_USE_STRLEN);
    } else {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Configuration callback not set");
    }

    return ESP_OK;
}

// 解析配置表单数据
void WebServer::parse_config_form_data(const char* data, MotorActionConfig& config) {
    // 完整表单语义：checkbox 未勾选时不会出现在提交数据里
    config.swap_lr = config.invert_left = config.invert_right = false;

    char* str = strdup(data);
    char* token = strtok(str, "&");

    while (token != NULL) {
        char* eq_pos = strchr(token, '=');
        if (eq_pos) {
            *eq_pos = '\0';
            char* key = token;
            char* value = eq_pos + 1;

            if (strcmp(key, "forward_ms") == 0) {
                config.forward_duration_ms = atoi(value);
            } else if (strcmp(key, "backward_ms") == 0) {
                config.backward_duration_ms = atoi(value);
            } else if (strcmp(key, "left_turn_ms") == 0) {
config.left_turn_duration_ms = atoi(value);
            } else if (strcmp(key, "right_turn_ms") == 0) {
                config.right_turn_duration_ms = atoi(value);
            } else if (strcmp(key, "spin_ms") == 0) {
                config.spin_duration_ms = atoi(value);
            } else if (strcmp(key, "wiggle_ms") == 0) {
                config.wiggle_duration_ms = atoi(value);
            } else if (strcmp(key, "dance_ms") == 0) {
                config.dance_duration_ms = atoi(value);
            } else if (strcmp(key, "quick_fwd_ms") == 0) {
                config.quick_forward_duration_ms = atoi(value);
            } else if (strcmp(key, "quick_bwd_ms") == 0) {
                config.quick_backward_duration_ms = atoi(value);
            } else if (strcmp(key, "def_speed_pct") == 0) {
                config.default_speed_percent = atoi(value);
            } else if (strcmp(key, "swap_lr") == 0) {
                config.swap_lr = (strcmp(value, "on") == 0 || strcmp(value, "1") == 0 ||
strcmp(value, "true") == 0);
            } else if (strcmp(key, "invert_left") == 0) {
                config.invert_left = (strcmp(value, "on") == 0 || strcmp(value, "1") == 0 ||
                                      strcmp(value, "true") == 0);
            } else if (strcmp(key, "invert_right") == 0) {
                config.invert_right = (strcmp(value, "on") == 0 || strcmp(value, "1") == 0 ||
                                       strcmp(value, "true") == 0);
            }
        }
        token = strtok(NULL, "&");
    }

    free(str);
}

// 获取配置页面HTML
const char* WebServer::get_config_html_page() {
    static const char config_html_page[] = R"html(
<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<title>设备设置</title>
<style>
  body { font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", sans-serif;
         background:#16213e; color:#e6e6e6; margin:0; padding:28px 20px;
display:flex; align-items:center; justify-content:center; min-height:100vh; }
  .box { max-width:480px; background:rgba(255,255,255,0.06); border:1px solid rgba(255,255,255,0.12);
         border-radius:16px; padding:22px; }
  h2 { font-size:18px; margin:0 0 12px; }
  p  { font-size:14px; line-height:1.7; color:#aab3c0; margin:0 0 10px; }
  a  { color:#55c8ff; text-decoration:none; font-size:14px; }
</style>
</head>
<body>
  <div class="box">
    <h2>本设备已移除电机功能</h2>
    <p>当前固件只保留语音对话与屏幕表情，不再提供电机动作、速度与接线修正配置。</p>
    <p>唤醒 / 打断、表情切换请回首页操作。</p>
    <a href="/">← 返回首页</a>
  </div>
</body>
</html>
)html";

    return config_html_page;
}

// ════════════════════════════════════════════════════════════════════════════
//  会话控制（5 分钟窗口）
// ════════════════════════════════════════════════════════════════════════════

// 5 分钟定时器任务：到点自动 EndSession
void WebServer::session_timer_task(void* arg) {
    WebServer* srv = static_cast<WebServer*>(arg);
    const TickType_t end = xTaskGetTickCount() + pdMS_TO_TICKS(kSessionDurationMs);
while (xTaskGetTickCount() < end) {
        // 续期检查：EndSession 会在 srv->session_active_ = false 时删掉本 task
        vTaskDelay(pdMS_TO_TICKS(500));
        if (!srv->session_active_) {
            break;  // 已被外部 EndSession
        }
    }
    if (srv->session_active_) {
        ESP_LOGI(TAG, "Web session 5 min expired, ending");
        srv->EndSession();   // 内部已推送锁定消息，此处不重复推
    }
    vTaskDelete(nullptr);
}

void WebServer::CancelSessionTimer() {
    // ⚠️ 必须先清句柄、再删任务，且绝不删"当前任务自身"：
    //   ─── 踩过的坑 ────────────────────────────────────────────
    //   本函数有两条调用路径：
    //     A) 外部任务（httpd 收到消息）→ 删掉旧的定时器任务 → 安全
    //     B) 定时器任务自己到点 → EndSession() → 调本函数 → 自杀！
    //   路径 B 下 vTaskDelete(自己的句柄) 会让 FreeRTOS 立即切走，
    //   "session_timer_handle_ = nullptr" 这行**永远不会执行** → 句柄悬空；
    //   下一次 StartSessionTimerLocked() 拿这个悬空句柄再调 vTaskDelete()
    //   → 破坏 FreeRTOS 内部链表 / 堆 → 随机 crash。
    //   更糟的是 EndSession() 持着 session_mutex_ 自杀 → 锁永不释放
    //   → 之后每次唤醒都要拿这把锁（portMAX_DELAY）→ 主事件循环挂死。
TaskHandle_t h = session_timer_handle_;
    if (h) {
        session_timer_handle_ = nullptr;               // 1) 先清句柄，杜绝二次删除
        if (h != xTaskGetCurrentTaskHandle()) {        // 2) 只删别人，不删自己
            vTaskDelete(h);
        }
        // h == 自己：什么都不做，由任务末尾的 vTaskDelete(nullptr) 正常收尾
    }
}

void WebServer::StartSessionTimerLocked() {
    CancelSessionTimer();
    if (!server_handle_) return;  // httpd 没起来就别开
    BaseType_t rc = xTaskCreate(session_timer_task, "ws_session",
                                2048, this, 1, &session_timer_handle_);
    if (rc != pdPASS) {
        ESP_LOGE(TAG, "Failed to create session timer task");
        session_timer_handle_ = nullptr;
    }
}

void WebServer::StartSession() {
    if (!session_mutex_) { ESP_LOGW(TAG, "StartSession: no mutex"); return; }
    xSemaphoreTake(session_mutex_, portMAX_DELAY);
    bool was_active = session_active_;
    session_active_ = true;
    session_end_ms_ = (esp_timer_get_time() / 1000) + (int64_t)kSessionDurationMs;
if (!was_active) {
        ESP_LOGI(TAG, "Web session STARTED (5 min) - WS clients=%u", (unsigned)ws_clients_.size());
    } else {
        ESP_LOGI(TAG, "Web session RENEWED (5 min)");
    }
    StartSessionTimerLocked();
    xSemaphoreGive(session_mutex_);
}

void WebServer::EndSession() {
    if (!session_mutex_) return;
    bool was_active = false;
    bool had_control = false;

    // ① 持锁期间**只改状态位**（纯内存操作）。
    //    绝不在这里做：调回调、阻塞式 I/O、vTaskDelete（尤其不能自杀——
    //    自杀会让下面的 xSemaphoreGive 永远执行不到，锁被永久带走）。
    xSemaphoreTake(session_mutex_, portMAX_DELAY);
    was_active   = session_active_;
    had_control  = control_mode_;
    session_active_      = false;
    session_end_ms_      = 0;
    control_mode_        = false;
    control_mode_end_ms_ = 0;
    xSemaphoreGive(session_mutex_);     // ← 先放锁

    // ② 放锁后再取消定时器。若本函数是由定时器任务自己调进来的，
    //    CancelSessionTimer() 内部会跳过自杀，于是代码能
