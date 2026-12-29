/*
 * hid_bridge.c — HID bridge compiled into the app (no huawei-mouse-tune subprocess needed)
 *
 * Communicates directly with the HUAWEI Mouse CD28/CD28S control interface via
 * IOKit HID (USB wired 0x10DA/0x10DC; NearLink dongle 0x10DB/0x10DD; 64-byte
 * input/output reports):
 *   - Read status: polling rate, active DPI stage, DPI per stage, battery, firmware, connection mode
 *   - Set polling rate (125/250/500/1000/2000/4000/8000; 8000 is USB wired only)
 *   - Set DPI for the active stage (X/Y linked)
 *   - Switch the active DPI stage (1-4)
 *
 * Independently implemented from the public protocol documentation at
 * peryixing-lab/GoPlay-macOS (docs/protocol.md):
 *   64-byte frame: [0]=reportID (0x05 dongle / 0x04 wired), [1..2]=LE16 checksum (sum of bytes 3..63),
 *   [3]=cmd, [4]=length, [5..6]=LE16 addr, [7]=status (0x00 request), [8..63]=payload (max 56)
 *   cmd: 0xAA dongle online ping, 0x1A battery, 0xF9 firmware, 0x05 read profile,
 *        0x01 begin write, 0x06 write profile, 0x02 commit
 *   56-byte profile: [11]=polling rate index (0..6 = 125..8000), [12]=active stage (0..3),
 *                    from [14+i*9], 9 bytes per DPI stage: enabled, xyIndependent, LE16 rawX, LE16 rawY, r, g, b
 *   DPI encoding: raw = dpi/50 - 1, dpi = (raw + 1) * 50 (100..30000, rounded to 50)
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/hid/IOHIDManager.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/hid/IOHIDKeys.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define HM_FRAME 64
#define HM_PAYLOAD 56
#define HM_RETRIES 3
#define HM_TIMEOUT_MS 1000

typedef struct {
    int rate_hz;              /* Current polling rate; -1 if unknown */
    int supported_mask;       /* bit0..6 -> 125/250/500/1000/2000/4000/8000 */
    int active_stage;         /* 1..4; -1 if unknown */
    int stage_count;          /* 4 */
    int stage_enabled[4];
    int stage_dpi_x[4];
    int stage_dpi_y[4];
    int stage_xy_indep[4];
    int battery_pct;          /* -1 if unknown */
    int power_state;          /* 0 = battery power, 1 = charging/external power, -1 = unknown */
    char firmware[32];
    char mode[64];
    char device[64];
} hm_status_t;

typedef struct {
    IOHIDManagerRef mgr;
    IOHIDDeviceRef dev;
    uint8_t report_id;
    int is_dongle;
    int is_wired;
    uint8_t input_buf[HM_FRAME];
    uint8_t expected_cmd;
    int has_expected;
    uint8_t response[HM_FRAME];
    int got_response;
    CFRunLoopRef run_loop;
} hm_dev_t;

enum {
    HM_OK = 0,
    HM_ERR_NO_DEVICE = 1,
    HM_ERR_NOT_PERMITTED = 2,
    HM_ERR_TIMEOUT = 3,
    HM_ERR_BAD_STATUS = 4,
    HM_ERR_IO = 5,
    HM_ERR_DATA = 6,
};

static const int kRates[7] = {125, 250, 500, 1000, 2000, 4000, 8000};

/* UI languages: 0=English (default), 1=Simplified Chinese, 2=Traditional Chinese, 3=Japanese, 4=Korean */
enum {
    HM_LANG_EN = 0,
    HM_LANG_ZH_HANS = 1,
    HM_LANG_ZH_HANT = 2,
    HM_LANG_JA = 3,
    HM_LANG_KO = 4,
};

static int g_hm_lang = HM_LANG_EN;

void hm_set_lang(int lang) {
    if (lang >= HM_LANG_EN && lang <= HM_LANG_KO) g_hm_lang = lang;
}

/* Select localized text for the current language; unknown languages fall back to English. */
static const char *hm_t(const char *en, const char *hans, const char *hant,
                        const char *ja, const char *ko) {
    switch (g_hm_lang) {
        case HM_LANG_ZH_HANS: return hans;
        case HM_LANG_ZH_HANT: return hant;
        case HM_LANG_JA: return ja;
        case HM_LANG_KO: return ko;
        default: return en;
    }
}

static void hm_set_err(char *err, size_t len, const char *msg) {
    if (err && len) snprintf(err, len, "%s", msg);
}

static void hm_error_text(int rc, const char *ctx, char *err, size_t len) {
    if (!err || !len) return;
    switch (rc) {
        case HM_ERR_NO_DEVICE:
            hm_set_err(err, len, hm_t(
                "HUAWEI Mouse CD28/CD28S control interface not found.",
                "没有找到 HUAWEI Mouse CD28/CD28S 的控制接口。",
                "找不到 HUAWEI Mouse CD28/CD28S 的控制介面。",
                "HUAWEI Mouse CD28/CD28S の制御インターフェースが見つかりません。",
                "HUAWEI Mouse CD28/CD28S 제어 인터페이스를 찾을 수 없습니다."));
            break;
        case HM_ERR_NOT_PERMITTED:
            hm_set_err(err, len, hm_t(
                "No permission to access the HID device. Grant Input Monitoring to this app in System Settings → Privacy & Security.",
                "没有权限访问 HID 设备。请到 系统设置 → 隐私与安全性 → 输入监控 授权本 App。",
                "沒有權限存取 HID 裝置。請前往 系統設定 → 隱私權與安全性 → 輸入監控 授權本 App。",
                "HID デバイスへのアクセス権限がありません。システム設定 → プライバシーとセキュリティ → 入力監視 でこの App を許可してください。",
                "HID 장치에 접근할 권한이 없습니다. 시스템 설정 → 개인정보 보호 및 보안 → 입력 모니터링에서 이 앱을 허용하세요."));
            break;
        case HM_ERR_TIMEOUT:
            hm_set_err(err, len, hm_t(
                "The mouse timed out (it may be asleep—move the mouse and try again).",
                "鼠标响应超时（可能休眠了，请动一下鼠标再试）。",
                "滑鼠回應逾時（可能休眠了，請動一下滑鼠再試）。",
                "マウスが応答しません（スリープ中の可能性があります。マウスを動かしてもう一度お試しください）。",
                "마우스 응답이 시간 초과되었습니다(잠들어 있을 수 있으니 마우스를 움직인 후 다시 시도하세요)."));
            break;
        case HM_ERR_BAD_STATUS:
            hm_set_err(err, len, hm_t(
                "The mouse returned an error status (0xFF/0xFE).",
                "鼠标返回错误状态（0xFF/0xFE）。",
                "滑鼠回傳錯誤狀態（0xFF/0xFE）。",
                "マウスからエラー ステータス (0xFF/0xFE) が返されました。",
                "마우스가 오류 상태(0xFF/0xFE)를 반환했습니다."));
            break;
        case HM_ERR_DATA:
            hm_set_err(err, len, hm_t(
                "The configuration data returned by the mouse is invalid.",
                "鼠标返回的配置数据异常。",
                "滑鼠回傳的設定資料異常。",
                "マウスから返された設定データが不正です。",
                "마우스가 반환한 구성 데이터가 잘못되었습니다."));
            break;
        default:
            (void)ctx;
            hm_set_err(err, len, hm_t(
                "HID communication failed.",
                "HID 通信失败。",
                "HID 通訊失敗。",
                "HID 通信に失敗しました。",
                "HID 통신에 실패했습니다."));
            break;
    }
}

static int hm_rate_index(int hz) {
    for (int i = 0; i < 7; i++) {
        if (kRates[i] == hz) return i;
    }
    return -1;
}

static int hm_normalize_dpi(int dpi) {
    if (dpi < 100) dpi = 100;
    if (dpi > 30000) dpi = 30000;
    int rounded = ((dpi + 25) / 50) * 50;
    if (rounded < 100) rounded = 100;
    if (rounded > 30000) rounded = 30000;
    return rounded;
}

static uint16_t hm_encode_dpi(int dpi) {
    return (uint16_t)(hm_normalize_dpi(dpi) / 50 - 1);
}

static int hm_prop_int(IOHIDDeviceRef dev, CFStringRef key, int *out) {
    CFTypeRef v = IOHIDDeviceGetProperty(dev, key);
    if (!v || CFGetTypeID(v) != CFNumberGetTypeID()) return 0;
    int x = 0;
    if (!CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &x)) return 0;
    if (out) *out = x;
    return 1;
}

static void hm_input_cb(void *context, IOReturn result, void *sender,
                        IOHIDReportType type, uint32_t reportID,
                        uint8_t *report, CFIndex reportLength) {
    (void)result; (void)sender; (void)type; (void)reportID;
    hm_dev_t *d = (hm_dev_t *)context;
    if (!d || !report || reportLength < 8 || !d->has_expected || d->got_response) return;
    if (report[0] == d->report_id && report[3] == d->expected_cmd) {
        memset(d->response, 0, HM_FRAME);
        CFIndex n = reportLength < HM_FRAME ? reportLength : HM_FRAME;
        memcpy(d->response, report, (size_t)n);
        d->got_response = 1;
        if (d->run_loop) CFRunLoopStop(d->run_loop);
    }
}

static void hm_build_frame(uint8_t report_id, uint8_t cmd, uint8_t length, uint16_t addr,
                           const uint8_t *payload, int payload_len, int checksum,
                           uint8_t out[HM_FRAME]) {
    memset(out, 0, HM_FRAME);
    out[0] = report_id;
    out[3] = cmd;
    out[4] = length;
    out[5] = (uint8_t)(addr & 0xFF);
    out[6] = (uint8_t)((addr >> 8) & 0xFF);
    int n = payload_len < HM_PAYLOAD ? payload_len : HM_PAYLOAD;
    if (n < 0) n = 0;
    if (payload && n > 0) memcpy(out + 8, payload, (size_t)n);
    if (checksum) {
        uint32_t sum = 0;
        for (int i = 3; i < HM_FRAME; i++) sum += out[i];
        out[1] = (uint8_t)(sum & 0xFF);
        out[2] = (uint8_t)((sum >> 8) & 0xFF);
    }
}

static int hm_send_recv(hm_dev_t *d, uint8_t cmd, uint8_t length, uint16_t addr,
                        const uint8_t *payload, int payload_len, int checksum,
                        uint8_t out[HM_FRAME]) {
    uint8_t frame[HM_FRAME];
    hm_build_frame(d->report_id, cmd, length, addr, payload, payload_len, checksum, frame);
    for (int attempt = 0; attempt < HM_RETRIES; attempt++) {
        if (attempt > 0) usleep(30000);
        d->expected_cmd = cmd;
        d->has_expected = 1;
        d->got_response = 0;
        d->run_loop = CFRunLoopGetCurrent();

        IOReturn r = IOHIDDeviceSetReport(d->dev, kIOHIDReportTypeOutput, d->report_id, frame, HM_FRAME);
        if (r != kIOReturnSuccess) {
            d->has_expected = 0;
            d->run_loop = NULL;
            if (r == kIOReturnNotPermitted) return HM_ERR_NOT_PERMITTED;
            return HM_ERR_IO;
        }

        CFAbsoluteTime deadline = CFAbsoluteTimeGetCurrent() + (double)HM_TIMEOUT_MS / 1000.0;
        while (!d->got_response) {
            CFAbsoluteTime remain = deadline - CFAbsoluteTimeGetCurrent();
            if (remain <= 0) break;
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, remain < 0.05 ? remain : 0.05, true);
        }
        d->has_expected = 0;
        d->run_loop = NULL;

        if (!d->got_response) {
            if (attempt == HM_RETRIES - 1) return HM_ERR_TIMEOUT;
            continue;
        }
        if (d->response[7] == 0xFF || d->response[7] == 0xFE) {
            if (attempt == HM_RETRIES - 1) return HM_ERR_BAD_STATUS;
            continue;
        }
        memcpy(out, d->response, HM_FRAME);
        return HM_OK;
    }
    return HM_ERR_TIMEOUT;
}

static void hm_close(hm_dev_t *d) {
    if (d->dev) {
        IOHIDDeviceUnscheduleFromRunLoop(d->dev, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
        IOHIDDeviceRegisterInputReportCallback(d->dev, d->input_buf, HM_FRAME, NULL, NULL);
        IOHIDDeviceClose(d->dev, 0);
        CFRelease(d->dev);
        d->dev = NULL;
    }
    if (d->mgr) {
        IOHIDManagerClose(d->mgr, 0);
        CFRelease(d->mgr);
        d->mgr = NULL;
    }
}

static int hm_open(hm_dev_t *d, char *err, size_t errlen) {
    memset(d, 0, sizeof(*d));
    IOHIDManagerRef mgr = IOHIDManagerCreate(kCFAllocatorDefault, 0);
    if (!mgr) {
        hm_set_err(err, errlen, hm_t(
            "Unable to create HID manager.",
            "无法创建 HID 管理器。",
            "無法建立 HID 管理員。",
            "HID マネージャーを作成できません。",
            "HID 관리자를 만들 수 없습니다."));
        return HM_ERR_IO;
    }
    int vid = 0x12D1;
    CFNumberRef vid_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &vid);
    const void *keys[1] = {CFSTR(kIOHIDVendorIDKey)};
    const void *vals[1] = {vid_num};
    CFDictionaryRef matching = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 1,
                                                   &kCFTypeDictionaryKeyCallBacks,
                                                   &kCFTypeDictionaryValueCallBacks);
    CFRelease(vid_num);
    if (!matching) {
        CFRelease(mgr);
        hm_set_err(err, errlen, hm_t(
            "Unable to create HID matching rule.",
            "无法创建 HID 匹配规则。",
            "無法建立 HID 比對規則。",
            "HID マッチングルールを作成できません。",
            "HID 일치 규칙을 만들 수 없습니다."));
        return HM_ERR_IO;
    }
    IOHIDManagerSetDeviceMatching(mgr, matching);
    CFRelease(matching);

    IOReturn mr = IOHIDManagerOpen(mgr, 0);
    if (mr != kIOReturnSuccess) {
        IOHIDManagerClose(mgr, 0);
        CFRelease(mgr);
        if (mr == kIOReturnNotPermitted) {
            hm_error_text(HM_ERR_NOT_PERMITTED, "open", err, errlen);
            return HM_ERR_NOT_PERMITTED;
        }
        hm_error_text(HM_ERR_IO, "open manager", err, errlen);
        return HM_ERR_IO;
    }
    d->mgr = mgr;

    CFSetRef devs = IOHIDManagerCopyDevices(mgr);
    IOHIDDeviceRef chosen = NULL;
    int chosen_wired = 0, chosen_loc = 0, chosen_pid = 0;
    if (devs) {
        CFIndex cnt = CFSetGetCount(devs);
        const void **arr = (const void **)malloc(sizeof(void *) * (size_t)(cnt > 0 ? cnt : 1));
        if (arr) {
            CFSetGetValues(devs, arr);
            for (CFIndex i = 0; i < cnt; i++) {
                IOHIDDeviceRef dev = (IOHIDDeviceRef)arr[i];
                int pid = 0, max_out = 0, loc = 0;
                if (!hm_prop_int(dev, CFSTR(kIOHIDProductIDKey), &pid)) continue;
                hm_prop_int(dev, CFSTR(kIOHIDMaxOutputReportSizeKey), &max_out);
                hm_prop_int(dev, CFSTR(kIOHIDLocationIDKey), &loc);
                int wired = (pid == 0x10DA || pid == 0x10DC);
                int dongle = (pid == 0x10DB || pid == 0x10DD);
                if (!wired && !dongle) continue;
                if (max_out < HM_FRAME) continue;
                int better = 0;
                if (!chosen) better = 1;
                else if (wired && !chosen_wired) better = 1;
                else if (wired == chosen_wired && loc < chosen_loc) better = 1;
                if (better) {
                    chosen = dev;
                    chosen_wired = wired;
                    chosen_loc = loc;
                    chosen_pid = pid;
                }
            }
            free(arr);
        }
        CFRelease(devs);
    }
    if (!chosen) {
        hm_close(d);
        hm_error_text(HM_ERR_NO_DEVICE, "find", err, errlen);
        return HM_ERR_NO_DEVICE;
    }
    CFRetain(chosen);
    d->dev = chosen;
    d->is_wired = chosen_wired;
    d->is_dongle = !chosen_wired;
    d->report_id = chosen_wired ? 0x04 : 0x05;
    (void)chosen_pid;

    IOReturn orr = IOHIDDeviceOpen(d->dev, 0);
    if (orr != kIOReturnSuccess) {
        hm_close(d);
        if (orr == kIOReturnNotPermitted) {
            hm_error_text(HM_ERR_NOT_PERMITTED, "device open", err, errlen);
            return HM_ERR_NOT_PERMITTED;
        }
        hm_error_text(HM_ERR_IO, "open mouse control interface", err, errlen);
        return HM_ERR_IO;
    }
    IOHIDDeviceRegisterInputReportCallback(d->dev, d->input_buf, HM_FRAME, hm_input_cb, d);
    IOHIDDeviceScheduleWithRunLoop(d->dev, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
    return HM_OK;
}

static int hm_ensure_awake(hm_dev_t *d, char *err, size_t errlen) {
    if (!d->is_dongle) return HM_OK;
    uint8_t resp[HM_FRAME];
    int rc = hm_send_recv(d, 0xAA, 0, 0, NULL, 0, 1, resp);
    if (rc) {
        hm_error_text(rc, "dongle ping", err, errlen);
        return rc;
    }
    if (resp[8] != 0xFF) {
        hm_set_err(err, errlen, hm_t(
            "The mouse is asleep (no response to the dongle ping). Move the mouse and try again.",
            "鼠标在休眠（星闪接收器 ping 未唤醒），请动一下鼠标再试。",
            "滑鼠在休眠（星閃接收器 ping 未喚醒），請動一下滑鼠再試。",
            "マウスはスリープ中です（レシーバーの ping に応答しません）。マウスを動かしてもう一度お試しください。",
            "마우스가 잠들어 있습니다(동글 핑에 응답하지 않음). 마우스를 움직인 후 다시 시도하세요."));
        return HM_ERR_TIMEOUT;
    }
    return HM_OK;
}

static int hm_read_profile(hm_dev_t *d, uint8_t profile[HM_PAYLOAD], char *err, size_t errlen) {
    uint8_t resp[HM_FRAME];
    int rc = hm_send_recv(d, 0x05, 0x38, 0x0000, NULL, 0, 1, resp);
    if (rc) {
        hm_error_text(rc, "read profile", err, errlen);
        return rc;
    }
    uint8_t idx = resp[8];
    if (idx >= 5) {
        hm_set_err(err, errlen, hm_t(
            "Invalid configuration slot index.",
            "配置槽位索引异常。",
            "設定槽位索引異常。",
            "設定スロットのインデックスが異常です。",
            "구성 슬롯 인덱스가 잘못되었습니다."));
        return HM_ERR_DATA;
    }
    rc = hm_send_recv(d, 0x05, 0x38, (uint16_t)((uint16_t)idx << 7), NULL, 0, 1, resp);
    if (rc) {
        hm_error_text(rc, "read profile", err, errlen);
        return rc;
    }
    memcpy(profile, resp + 8, HM_PAYLOAD);
    profile[0] = idx;
    return HM_OK;
}

static int hm_write_profile(hm_dev_t *d, const uint8_t profile[HM_PAYLOAD], char *err, size_t errlen) {
    int rc = hm_ensure_awake(d, err, errlen);
    if (rc) return rc;
    uint8_t resp[HM_FRAME];
    rc = hm_send_recv(d, 0x01, 0, 0, NULL, 0, 1, resp);
    if (rc) { hm_error_text(rc, "begin config write", err, errlen); return rc; }
    uint8_t idx = profile[0];
    rc = hm_send_recv(d, 0x06, 0x38, 0x0000, profile, HM_PAYLOAD, 1, resp);
    if (rc) { hm_error_text(rc, "write profile", err, errlen); return rc; }
    if (idx > 0) {
        rc = hm_send_recv(d, 0x06, 0x38, (uint16_t)((uint16_t)idx << 7), profile, HM_PAYLOAD, 1, resp);
        if (rc) { hm_error_text(rc, "write profile", err, errlen); return rc; }
    }
    usleep(5000);
    rc = hm_send_recv(d, 0x02, 0, 0, NULL, 0, 1, resp);
    if (rc) { hm_error_text(rc, "commit config", err, errlen); return rc; }
    return HM_OK;
}

/* Read mouse status; returns 0 on success. */
int hm_read_status(hm_status_t *out, char *err, size_t errlen) {
    if (!out) return HM_ERR_DATA;
    memset(out, 0, sizeof(*out));
    out->rate_hz = -1;
    out->active_stage = -1;
    out->stage_count = 4;
    out->battery_pct = -1;
    out->power_state = -1;

    hm_dev_t d;
    int rc = hm_open(&d, err, errlen);
    if (rc) return rc;
    rc = hm_ensure_awake(&d, err, errlen);
    if (rc) { hm_close(&d); return rc; }

    uint8_t profile[HM_PAYLOAD];
    rc = hm_read_profile(&d, profile, err, errlen);
    if (rc) { hm_close(&d); return rc; }

    int rate_idx = profile[11];
    if (rate_idx <= 6) out->rate_hz = kRates[rate_idx];
    int max_idx = d.is_wired ? 6 : 5;
    out->supported_mask = 0;
    for (int i = 0; i <= max_idx && i <= 6; i++) out->supported_mask |= (1 << i);
    if (rate_idx <= 6) out->supported_mask |= (1 << rate_idx);

    if (profile[12] <= 3) out->active_stage = (int)profile[12] + 1;
    for (int i = 0; i < 4; i++) {
        int off = 14 + i * 9;
        int enabled = profile[off] != 0;
        int xy = profile[off + 1] != 0;
        uint16_t raw_x = (uint16_t)profile[off + 2] | ((uint16_t)profile[off + 3] << 8);
        uint16_t raw_y = (uint16_t)profile[off + 4] | ((uint16_t)profile[off + 5] << 8);
        int dx = ((int)raw_x + 1) * 50;
        int dy = xy ? ((int)raw_y + 1) * 50 : dx;
        out->stage_enabled[i] = enabled;
        out->stage_xy_indep[i] = xy;
        out->stage_dpi_x[i] = dx;
        out->stage_dpi_y[i] = dy;
    }

    uint8_t resp[HM_FRAME];
    if (hm_send_recv(&d, 0x1A, 0x06, 0, NULL, 0, 1, resp) == HM_OK) {
        out->battery_pct = (int)resp[8];
        out->power_state = (int)resp[9];
    }
    if (hm_send_recv(&d, 0xF9, 0, 0, NULL, 0, 0, resp) == HM_OK) {
        size_t j = 0;
        for (int i = 4; i < 18 && j + 1 < sizeof(out->firmware); i++) {
            uint8_t c = resp[i];
            if (c == 0) break;
            if (c >= 0x20 && c <= 0x7E) out->firmware[j++] = (char)c;
        }
        out->firmware[j] = 0;
    }

    /* Stable identifier; the UI localizes it. The Rust side checks contains("USB") for wired mode. */
    snprintf(out->mode, sizeof(out->mode), "%s", d.is_wired ? "USB" : "NearLink");
    snprintf(out->device, sizeof(out->device), "HUAWEI Mouse CD28S");
    hm_close(&d);
    return HM_OK;
}

/* Set the polling rate; returns 0 on success. */
int hm_set_rate(int hz, char *err, size_t errlen) {
    int ridx = hm_rate_index(hz);
    if (ridx < 0) {
        snprintf(err, errlen, hm_t(
            "Unsupported polling rate: %d Hz.",
            "不支持的回报率 %d Hz。",
            "不支援的回報率 %d Hz。",
            "ポーリングレート %d Hz はサポートされていません。",
            "지원하지 않는 폴링 레이트 %d Hz입니다."), hz);
        return HM_ERR_DATA;
    }
    hm_dev_t d;
    int rc = hm_open(&d, err, errlen);
    if (rc) return rc;
    rc = hm_ensure_awake(&d, err, errlen);
    if (rc) { hm_close(&d); return rc; }
    uint8_t profile[HM_PAYLOAD];
    rc = hm_read_profile(&d, profile, err, errlen);
    if (rc) { hm_close(&d); return rc; }
    int max_idx = d.is_wired ? 6 : 5;
    if (ridx > max_idx) {
        const char *mode = d.is_wired
            ? hm_t("USB wired", "USB 有线", "USB 有線", "USB 有線", "USB 유선")
            : hm_t("NearLink dongle", "星闪接收器", "星閃接收器", "NearLink レシーバー", "NearLink 동글");
        snprintf(err, errlen, hm_t(
            "%s doesn't support a %d Hz polling rate.",
            "%s 不支持 %d Hz 回报率。",
            "%s 不支援 %d Hz 回報率。",
            "%s は %d Hz のポーリングレートに対応していません。",
            "%s에서는 %d Hz 폴링 레이트를 지원하지 않습니다."), mode, hz);
        hm_close(&d);
        return HM_ERR_DATA;
    }
    if (profile[11] == (uint8_t)ridx) {
        hm_close(&d);
        return HM_OK;
    }
    profile[11] = (uint8_t)ridx;
    rc = hm_write_profile(&d, profile, err, errlen);
    if (rc) { hm_close(&d); return rc; }
    uint8_t check[HM_PAYLOAD];
    rc = hm_read_profile(&d, check, err, errlen);
    if (rc == HM_OK && check[11] != (uint8_t)ridx) {
        hm_set_err(err, errlen, hm_t(
            "Readback after writing the polling rate didn't match; the setting may not have taken effect.",
            "写入回报率后读回不一致，设置可能未生效。",
            "寫入回報率後讀回不一致，設定可能未生效。",
            "ポーリングレートの書き込み後、読み戻し値が一致しませんでした。設定が反映されていない可能性があります。",
            "폴링 레이트를 쓴 뒤 다시 읽은 값이 일치하지 않습니다. 설정이 적용되지 않았을 수 있습니다."));
        hm_close(&d);
        return HM_ERR_IO;
    }
    hm_close(&d);
    return rc;
}

/* Set DPI for the active stage (X/Y linked); returns 0 on success. */
int hm_set_dpi(int dpi, char *err, size_t errlen) {
    int norm = hm_normalize_dpi(dpi);
    hm_dev_t d;
    int rc = hm_open(&d, err, errlen);
    if (rc) return rc;
    rc = hm_ensure_awake(&d, err, errlen);
    if (rc) { hm_close(&d); return rc; }
    uint8_t profile[HM_PAYLOAD];
    rc = hm_read_profile(&d, profile, err, errlen);
    if (rc) { hm_close(&d); return rc; }
    if (profile[12] > 3) {
        hm_set_err(err, errlen, hm_t(
            "The current stage data is invalid.",
            "当前档位数据异常。",
            "目前檔位資料異常。",
            "現在のステージデータが異常です。",
            "현재 단계 데이터가 잘못되었습니다."));
        hm_close(&d);
        return HM_ERR_DATA;
    }
    int off = 14 + (int)profile[12] * 9;
    uint16_t raw = hm_encode_dpi(norm);
    profile[off] = 1;
    profile[off + 1] = 0;
    profile[off + 2] = (uint8_t)(raw & 0xFF);
    profile[off + 3] = (uint8_t)(raw >> 8);
    profile[off + 4] = (uint8_t)(raw & 0xFF);
    profile[off + 5] = (uint8_t)(raw >> 8);
    rc = hm_write_profile(&d, profile, err, errlen);
    if (rc) { hm_close(&d); return rc; }
    uint8_t check[HM_PAYLOAD];
    rc = hm_read_profile(&d, check, err, errlen);
    if (rc == HM_OK) {
        int coff = 14 + (int)check[12] * 9;
        uint16_t craw = (uint16_t)check[coff + 2] | ((uint16_t)check[coff + 3] << 8);
        int got = ((int)craw + 1) * 50;
        if (got != norm) {
            snprintf(err, errlen, hm_t(
                "Readback after writing DPI is %d; the setting may not have taken effect.",
                "写入 DPI 后读回为 %d，设置可能未生效。",
                "寫入 DPI 後讀回為 %d，設定可能未生效。",
                "DPI の書き込み後、読み戻し値は %d です。設定が反映されていない可能性があります。",
                "DPI를 쓴 뒤 다시 읽은 값이 %d입니다. 설정이 적용되지 않았을 수 있습니다."), got);
            hm_close(&d);
            return HM_ERR_IO;
        }
    }
    hm_close(&d);
    return rc;
}

/* Switch the active DPI stage (1-4); returns 0 on success. */
int hm_set_stage(int stage, char *err, size_t errlen) {
    if (stage < 1 || stage > 4) {
        hm_set_err(err, errlen, hm_t(
            "Stage must be 1-4.",
            "档位应为 1-4。",
            "檔位應為 1-4。",
            "ステージは 1〜4 で指定してください。",
            "단계는 1-4여야 합니다."));
        return HM_ERR_DATA;
    }
    hm_dev_t d;
    int rc = hm_open(&d, err, errlen);
    if (rc) return rc;
    rc = hm_ensure_awake(&d, err, errlen);
    if (rc) { hm_close(&d); return rc; }
    uint8_t profile[HM_PAYLOAD];
    rc = hm_read_profile(&d, profile, err, errlen);
    if (rc) { hm_close(&d); return rc; }
    uint8_t target = (uint8_t)(stage - 1);
    if (profile[12] == target) {
        hm_close(&d);
        return HM_OK;
    }
    if (profile[14 + (int)target * 9] == 0) {
        snprintf(err, errlen, hm_t(
            "Stage %d is disabled.",
            "档位 %d 处于停用状态。",
            "檔位 %d 處於停用狀態。",
            "ステージ %d は無効になっています。",
            "%d단계가 비활성화되어 있습니다."), stage);
        hm_close(&d);
        return HM_ERR_DATA;
    }
    profile[12] = target;
    rc = hm_write_profile(&d, profile, err, errlen);
    if (rc) { hm_close(&d); return rc; }
    uint8_t check[HM_PAYLOAD];
    rc = hm_read_profile(&d, check, err, errlen);
    if (rc == HM_OK && check[12] != target) {
        hm_set_err(err, errlen, hm_t(
            "Readback after writing the stage didn't match; the setting may not have taken effect.",
            "写入档位后读回不一致，设置可能未生效。",
            "寫入檔位後讀回不一致，設定可能未生效。",
            "ステージの書き込み後、読み戻し値が一致しませんでした。設定が反映されていない可能性があります。",
            "단계를 쓴 뒤 다시 읽은 값이 일치하지 않습니다. 설정이 적용되지 않았을 수 있습니다."));
        hm_close(&d);
        return HM_ERR_IO;
    }
    hm_close(&d);
    return rc;
}
