#pragma STRING (far)
/*
 * PDU event log
 * Record (16 bytes): 0..3 sequence, 4..9 YY MO DD HH MM SS (all 0 = time not set),
 * 10 event, 11 outlet, 12..13 value, 14 = 0xA5, 15 = checksum
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include <local/flash_config.h>
#include <local/flash_api.h>
#include <salflash.h>
#include <web/web_api.h>
#include "pdu_log.h"

/* Keep the log below the reserved threshold and system-data flash sectors. */
#if (PDU_LOG_START + (PDU_LOG_SLOTS * 16UL) > FLSH_PDU_THR_START)
    #error "PDU log overlaps the threshold data sector"
#endif
#if (PDU_LOG_AUDIT_START + (PDU_LOG_AUDIT_SECTORS * 4096UL) > FLSH_PDU_THR_START)
    #error "PDU log audit area overlaps the threshold data sector"
#endif
#if (PDU_LOG_CRED_START + 4096UL > FLSH_PDU_THR_START)
    #error "PDU log credential area overlaps the threshold data sector"
#endif

extern volatile uint32 data current_time;          /* seconds counter */
extern uint8 uart_tx_hold;

static uint8  xdata rec[16];
static uint16 head = 0;                            /* next slot to write */
static uint32 next_seq = 1;
static uint8  ready = 0, disabled = 0;

static uint32 now_s(void);
static uint8 audit_name_safe(const char *name);
static void audit_store(const char *name);
static void audit_write_json(struct http_request_s *pReq);
static uint8 clear_account_load(uint8 *username, uint8 *password);
static void clear_account_store(const uint8 *username, const uint8 *password);
static void clear_account_delete(void);

/* clock: value at last RTC reply + seconds counter at that moment */
static uint8  xdata clk[6];                        /* YY MO DD HH MM SS */
static uint32 clk_tick = 0;
static uint8  clk_ok = 0;

/* state for change detection and polling */
static uint8  port_state = 0, trip_state = 0, have_state = 0, link_up = 1;
static uint32 t_boot = 0, t_status = 0, t_poll = 0, t_rtc = 0;
static uint8  booted = 0, boot_logged = 0, rtc_asked = 0;

static uint32 now_s(void)
{
    uint32 a, b;

    do
    {
        a = current_time;
        b = current_time;
    } while (a != b);

    return a;
}

/* ---------------- flash ---------------- */
static uint32 slot_addr(uint16 slot)
{
    return PDU_LOG_START + ((uint32)slot << 4);    /* no 32-bit multiply */
}

static void slot_read(uint16 slot)
{
    FLASH_READ(slot_addr(slot), rec, 16);
}

static uint8 rec_sum(void)
{
    uint8 i, s = 0x5A;
    for (i = 0; i < 15; i++) s += rec[i];
    return s;
}

static uint8 rec_valid(void)
{
    return (rec[14] == 0xA5 && rec[15] == rec_sum()) ? 1 : 0;
}

static uint8 rec_blank(void)
{
    uint8 i;
    for (i = 0; i < 16; i++) if (rec[i] != 0xFF) return 0;
    return 1;
}

static uint32 rec_seq(void)
{
    return ((uint32)rec[0] << 24) | ((uint32)rec[1] << 16) |
           ((uint32)rec[2] << 8)  |  (uint32)rec[3];
}

/* find the newest record; reads only a few records per sector */
static void log_init(void)
{
    uint8  s, k, best = 0, found = 0, sample_dirty = 0;
    uint16 i, base;
    uint32 q, best_seq = 0;

    if (ready) return;
    ready = 1;

    for (s = 0; s < 32; s++)
    {
        base = (uint16)s << 8;
        for (k = 0; k < 4; k++)
        {
            slot_read(base + k);
            if (!rec_blank()) sample_dirty = 1;
            if (rec_valid())
            {
                q = rec_seq();
                if (!found || q > best_seq) { best_seq = q; best = s; found = 1; }
                break;
            }
        }
    }

    if (!found)
    {
        /* Records are written sequentially from the start of each sector.
           If sector headers are blank, avoid a costly 8192-slot flash scan. */
        if (sample_dirty)
        {
            disabled = 1;
            printf("LOG: unexpected data in sector headers; logging disabled\r\n");
            return;
        }
        head = 0;
        next_seq = 1;
        return;
    }

    base = (uint16)best << 8;
    next_seq = best_seq + 1;
    for (i = 0; i < PDU_LOG_PER_SEC; i++)
    {
        slot_read(base + i);
        if (rec_blank()) break;
        if (rec_valid() && rec_seq() >= next_seq) next_seq = rec_seq() + 1;
    }
    head = (base + i) & (PDU_LOG_SLOTS - 1);
}

/* ---------------- clock ---------------- */
static uint8 days_in(uint8 yy, uint8 mo)
{
    if (mo == 2) return ((yy & 3) == 0) ? 29 : 28;
    if (mo == 4 || mo == 6 || mo == 9 || mo == 11) return 30;
    return 31;
}

static void clock_now(uint8 *t)
{
    uint32 el;
    uint16 h, m, s;

    if (!clk_ok) { memset(t, 0, 6); return; }

    memcpy(t, clk, 6);
    el = now_s() - clk_tick;
    h = t[3]; m = t[4]; s = t[5];

    while (el >= 86400UL) { el -= 86400UL; h += 24; }
    while (el >= 3600UL)  { el -= 3600UL;  h++; }
    while (el >= 60UL)    { el -= 60UL;    m++; }
    s += (uint16)el;

    if (s >= 60) { s -= 60; m++; }
    while (m >= 60) { m -= 60; h++; }
    while (h >= 24)
    {
        h -= 24;
        if (++t[2] > days_in(t[0], t[1]))
        {
            t[2] = 1;
            if (++t[1] > 12) { t[1] = 1; t[0]++; }
        }
    }
    t[3] = (uint8)h; t[4] = (uint8)m; t[5] = (uint8)s;
}

/* ---------------- add ---------------- */
void pdu_log_add(uint8 ev, uint8 outlet, uint16 value)
{
    uint8 t[6];

    log_init();
    if (disabled) return;

    /* entering a new sector: erase the oldest 256 records */
    if ((head & (PDU_LOG_PER_SEC - 1)) == 0)
    {
        slot_read(head);
        if (!rec_blank()) FLASH_ERASE_SECTOR(slot_addr(head));
    }

    clock_now(t);

    rec[0] = (uint8)(next_seq >> 24);
    rec[1] = (uint8)(next_seq >> 16);
    rec[2] = (uint8)(next_seq >> 8);
    rec[3] = (uint8)next_seq;
    memcpy(&rec[4], t, 6);
    rec[10] = ev;
    rec[11] = outlet;
    rec[12] = (uint8)(value >> 8);
    rec[13] = (uint8)value;
    rec[14] = 0xA5;
    rec[15] = rec_sum();

    FLASH_WRITE(slot_addr(head), rec, 16);

    slot_read(head);
    if (!rec_valid()) printf("LOG: write failed\r\n");

    head = (head + 1) & (PDU_LOG_SLOTS - 1);
    next_seq++;
}

/* ---------------- incoming lines ---------------- */
static uint16 num_after(const uint8 *s, const char *key)
{
    const char *p;
    uint16 v = 0;

    p = strstr((const char *)s, key);
    if (p == 0) return 0;
    p += strlen(key);
    while (*p >= '0' && *p <= '9') v = v * 10 + (uint16)(*p++ - '0');
    return v;
}

void pdu_log_rtc(const uint8 *line)
{
    uint16 y = num_after(line, "\"Y\":");

    if (y < 2020) return;                          /* RTC not set */

    clk[0] = (uint8)(y - 2000);
    clk[1] = (uint8)num_after(line, "\"MO\":");
    clk[2] = (uint8)num_after(line, "\"D\":");
    clk[3] = (uint8)num_after(line, "\"H\":");
    clk[4] = (uint8)num_after(line, "\"M\":");
    clk[5] = (uint8)num_after(line, "\"S\":");
    clk_tick = now_s();
    clk_ok = 1;
}

/* Use the time just submitted to the RTC immediately. Otherwise the
   "Clock updated" event would be stamped from the previous RTC snapshot. */
void pdu_log_clock_set(uint16 year, uint8 month, uint8 day,
                       uint8 hour, uint8 minute, uint8 second)
{
    if (year < 2020 || year > 2099 || month < 1 || month > 12 ||
        day < 1 || day > days_in((uint8)(year - 2000), month) ||
        hour > 23 || minute > 59 || second > 59)
        return;

    clk[0] = (uint8)(year - 2000);
    clk[1] = month;
    clk[2] = day;
    clk[3] = hour;
    clk[4] = minute;
    clk[5] = second;
    clk_tick = now_s();
    clk_ok = 1;
}

void pdu_log_alarm(const uint8 *line)
{
    uint8 outlet = (uint8)num_after(line, "\"OUTLET\":");

    if (outlet >= 1 && outlet <= 8)
        pdu_log_add(num_after(line, "\"ACTION\":") ? LOG_SCHED_ON : LOG_SCHED_OFF,
                    outlet, num_after(line, "\"ALARM_FIRED\":"));
}

/* call only with a line that passed status_line_ok() */
void pdu_log_status(const uint8 *line)
{
    const char *p;
    uint8 i, ports = 0, trips, bitv;

    t_status = now_s();

    if (strstr((const char *)line, "{\"V\":0.0,") != 0)   /* MCU1 data lost */
    {
        if (link_up) { link_up = 0; pdu_log_add(LOG_LINK_LOST, 0, 0); }
        return;
    }
    if (!link_up) { link_up = 1; pdu_log_add(LOG_LINK_OK, 0, 0); }

    p = strstr((const char *)line, "\"P\":[");
    if (p == 0) return;
    p += 5;
    for (i = 0; i < 8; i++)
        if (p[i << 1] == '1') ports |= (uint8)(1 << i);

    trips = (uint8)num_after(line, "\"T\":");

    if (have_state)
    {
        for (i = 0; i < 8; i++)
        {
            bitv = (uint8)(1 << i);
            if ((trips & bitv) && !(trip_state & bitv)) pdu_log_add(LOG_OVERLOAD, i + 1, 0);
            if (!(trips & bitv) && (trip_state & bitv)) pdu_log_add(LOG_TRIP_CLEAR, i + 1, 0);
            if ((ports ^ port_state) & bitv)
                pdu_log_add((ports & bitv) ? LOG_ON : LOG_OFF, i + 1,
                            (uint16)(((ports & bitv) == 0 && (trips & bitv)) ? 1 : 0));
        }
    }
    port_state = ports;
    trip_state = trips;
    have_state = 1;
}

/* ---------------- background polling ---------------- */
void pdu_log_poll(void)
{
    uint32 t = now_s();

    if (!booted)
    {
        booted = 1;
        t_boot = t_status = t_poll = t_rtc = t;
        return;
    }
    if (t - t_boot < 5) return;

    log_init();

    if (!boot_logged && (clk_ok || t - t_boot >= 20))
    {
        boot_logged = 1;
        pdu_log_add(LOG_POWER_UP, 0, 0);
    }

    if (link_up && t - t_status >= 60) { link_up = 0; pdu_log_add(LOG_LINK_LOST, 0, 0); }

    if (uart_tx_hold) return;                      /* another command is busy */
    if (t - t_poll < 3) return;                    /* one command at a time */

    if (!rtc_asked || t - t_rtc >= (clk_ok ? 3600UL : 30UL))
    {
        rtc_asked = 1;
        t_rtc = t_poll = t;
        printf("GET_RTC\r\n");
    }
    else if (t - t_status >= 10 && t - t_poll >= 10)
    {
        t_poll = t;
        printf("GET_STATUS\r\n");                  /* only if no page is polling */
    }
}

/* ---------------- web ---------------- */
static uint16 query_page(struct http_request_s *pReq)
{
    const char *p;

    if (pReq == 0) return 0;
    p = pReq->pPath ? (const char *)pReq->pPath : (const char *)pReq->path;
    if (p == 0) return 0;
    p = strstr(p, "get_log?page=");
    return p ? (uint16)atoi(p + 13) : 0;
}

/* 50 records per page, newest first */
int32 get_log(struct http_request_s *pReq)
{
    uint16 page, off, slot;
    uint8  n = 0, more = 1, first = 1;

    log_init();
    page = query_page(pReq);
    if (page > 163) page = 163;
    off = page * 50;

    WEB_BEGIN(pReq);
    WEB_STATUS(pReq, HTTP_STATUS_OK);
    WEB_HEADER(pReq, "Content-Type: application/json");
    WEB_HEADER(pReq, "Cache-Control: no-cache");
    WEB_PRINTF(pReq, "{\"off\":%d,\"r\":[", (uint16)disabled);

    while (n < 50)
    {
        if (disabled || off >= PDU_LOG_SLOTS) { more = 0; break; }
        slot = (head - 1 - off) & (PDU_LOG_SLOTS - 1);
        slot_read(slot);
        if (rec_blank()) { more = 0; break; }
        off++;
        n++;
        if (!rec_valid()) continue;

        if (!first) WEB_PUTS(pReq, ",");
        first = 0;
        WEB_PRINTF(pReq, "[%d,%d,%d,", (uint16)rec[4], (uint16)rec[5], (uint16)rec[6]);
        WEB_PRINTF(pReq, "%d,%d,%d,", (uint16)rec[7], (uint16)rec[8], (uint16)rec[9]);
        WEB_PRINTF(pReq, "%d,%d,%d,", (uint16)rec[10], (uint16)rec[11],
                   (uint16)(((uint16)rec[12] << 8) | rec[13]));
        if (rec[10] == LOG_CLEARED)
        {
            WEB_PUTS(pReq, "\"");
            audit_write_json(pReq);
            WEB_PUTS(pReq, "\"]");
        }
        else WEB_PUTS(pReq, "\"\"]");
    }

    WEB_PRINTF(pReq, "],\"more\":%d}", (uint16)more);
    WEB_END(pReq);
    return SUCCESS;
}

int32 log_clear(struct http_request_s *pReq)
{
    uint8 s, ok = 0;
    uint8 auth_error = 0;
    uint8 confirm_ok = 0;
    uint8 *pValue;
    uint8 username[SAL_FLSH_USR_USERNAME_LEN + 1];
    uint8 password[SAL_FLSH_USR_PASSWORD_LEN + 1];
    uint8 password2[SAL_FLSH_USR_PASSWORD_LEN + 1];
    uint8 account_user[SAL_FLSH_USR_USERNAME_LEN + 1];
    uint8 account_pass[SAL_FLSH_USR_PASSWORD_LEN + 1];
    uint8 device_user[SAL_FLSH_USR_USERNAME_LEN + 1];
    uint8 device_pass[SAL_FLSH_USR_PASSWORD_LEN + 1];
    uint8 action_set = 0, action_reset = 0, account_exists = 0;
    uint8 action_status = 0;

    if (pReq->method != HTTP_METHOD_POST)
    {
        WEB_BEGIN(pReq);
        WEB_STATUS(pReq, HTTP_STATUS_METHOD_NOT_ALLOWED);
        WEB_HEADER(pReq, "Content-Type: application/json");
        WEB_PUTS(pReq, "{\"status\":\"POST_REQUIRED\"}");
        WEB_END(pReq);
        return SUCCESS;
    }

    memset(username, 0, sizeof(username));
    memset(password, 0, sizeof(password));
    memset(password2, 0, sizeof(password2));
    memset(account_user, 0, sizeof(account_user));
    memset(account_pass, 0, sizeof(account_pass));
    memset(device_user, 0, sizeof(device_user));
    memset(device_pass, 0, sizeof(device_pass));
    WEB_VAR(pReq, "action", &pValue);
    if (pValue && strcmp((const char *)pValue, "set") == 0) action_set = 1;
    if (pValue && strcmp((const char *)pValue, "reset") == 0) action_reset = 1;
    if (pValue && strcmp((const char *)pValue, "status") == 0) action_status = 1;
    WEB_VAR(pReq, "username", &pValue);
    if (pValue && strlen((const char *)pValue) <= SAL_FLSH_USR_USERNAME_LEN)
        strcpy((char *)username, (const char *)pValue);
    else if (pValue) auth_error = 1;
    username[SAL_FLSH_USR_USERNAME_LEN] = '\0';
    WEB_VAR(pReq, "password", &pValue);
    if (pValue && strlen((const char *)pValue) <= SAL_FLSH_USR_PASSWORD_LEN)
        strcpy((char *)password, (const char *)pValue);
    else if (pValue) auth_error = 1;
    password[SAL_FLSH_USR_PASSWORD_LEN] = '\0';

    if (action_status)
    {
        account_exists = clear_account_load(account_user, account_pass);
    }
    else if (action_set)
    {
        WEB_VAR(pReq, "password2", &pValue);
        if (pValue && strlen((const char *)pValue) <= SAL_FLSH_USR_PASSWORD_LEN)
            strcpy((char *)password2, (const char *)pValue);
        else if (pValue) auth_error = 1;
        WEB_VAR(pReq, "confirm", &pValue);
        confirm_ok = (pValue && strcmp((const char *)pValue, "1") == 0);

        if (confirm_ok && !auth_error && audit_name_safe((const char *)username) &&
            strlen((const char *)password) >= 6 &&
            strcmp((const char *)password, (const char *)password2) == 0)
        {
            clear_account_store(username, password);
            ok = 1;
        }
        else auth_error = 1;
    }
    else if (action_reset)
    {
        WEB_VAR(pReq, "device_username", &pValue);
        if (pValue && strlen((const char *)pValue) <= SAL_FLSH_USR_USERNAME_LEN)
            strcpy((char *)device_user, (const char *)pValue);
        else auth_error = 1;
        WEB_VAR(pReq, "device_password", &pValue);
        if (pValue && strlen((const char *)pValue) <= SAL_FLSH_USR_PASSWORD_LEN)
            strcpy((char *)device_pass, (const char *)pValue);
        else auth_error = 1;
        sal_flash_sysAccount_get(account_user, account_pass);
        if (!auth_error && strcmp((const char *)device_user, (const char *)account_user) == 0 &&
            strcmp((const char *)device_pass, (const char *)account_pass) == 0)
        {
            clear_account_delete();
            ok = 1;
        }
        else auth_error = 1;
    }
    else
    {
        WEB_VAR(pReq, "confirm", &pValue);
        confirm_ok = (pValue && strcmp((const char *)pValue, "1") == 0);
        account_exists = clear_account_load(account_user, account_pass);
        if (confirm_ok && !auth_error && account_exists &&
            strcmp((const char *)username, (const char *)account_user) == 0 &&
            strcmp((const char *)password, (const char *)account_pass) == 0)
        {
            for (s = 0; s < 32; s++)
                FLASH_ERASE_SECTOR(slot_addr((uint16)s << 8));
            ready = 1;
            disabled = 0;
            head = 0;
            next_seq = 1;
            audit_store((const char *)username);
            pdu_log_add(LOG_CLEARED, 0, 0);
            ok = 1;
        }
        else auth_error = 1;
    }

    memset(password, 0, sizeof(password));
    memset(password2, 0, sizeof(password2));
    memset(account_pass, 0, sizeof(account_pass));
    memset(device_pass, 0, sizeof(device_pass));

    WEB_BEGIN(pReq);
    WEB_STATUS(pReq, HTTP_STATUS_OK);
    WEB_HEADER(pReq, "Content-Type: application/json");
    WEB_HEADER(pReq, "Cache-Control: no-store");
    if (action_status)
        WEB_PUTS(pReq, account_exists ? "{\"status\":\"EXISTS\"}" : "{\"status\":\"NO_ACCOUNT\"}");
    else if (ok) WEB_PUTS(pReq, "{\"status\":\"OK\"}");
    else if (!action_set && !action_reset && !account_exists)
        WEB_PUTS(pReq, "{\"status\":\"NO_ACCOUNT\"}");
    else if (auth_error || confirm_ok)
        WEB_PUTS(pReq, "{\"status\":\"AUTH\"}");
    else WEB_PUTS(pReq, "{\"status\":\"ERR\"}");
    WEB_END(pReq);
    return SUCCESS;
}

int32 get_log_page(struct http_request_s *pReq)
{
    WEB_BEGIN(pReq);
    WEB_STATUS(pReq, HTTP_STATUS_OK);
    WEB_HEADER(pReq, "Content-Type: text/html");
    WEB_PUTS(pReq,
        "<html><head><meta name=viewport content=\"width=device-width,initial-scale=1\"><title>Event Log</title><style>"
        "*{box-sizing:border-box}body{font-family:Arial,sans-serif;background:linear-gradient(135deg,#dbeafe,#f5f3ff 52%,#fff7ed);margin:0;padding:28px;color:#172033}"
        ".c{background:#ffffffed;border:1px solid white;border-radius:20px;padding:28px;max-width:1120px;margin:auto;box-shadow:0 20px 55px #25365b20}"
        ".head{display:flex;align-items:center;justify-content:space-between;gap:14px;flex-wrap:wrap;margin-bottom:20px}.title{margin:0;font-size:26px}.sub{color:#64748b;margin:6px 0 0;font-size:14px}"
        ".tools{display:flex;gap:9px;flex-wrap:wrap;margin:18px 0}.btn{border:0;border-radius:10px;padding:10px 15px;font-weight:700;cursor:pointer;transition:.15s;box-shadow:0 3px 8px #1112}.btn:hover{transform:translateY(-1px);filter:brightness(.97)}"
        ".nav{background:#e0e7ff;color:#3730a3}.csv{background:#d1fae5;color:#047857}.danger{background:linear-gradient(100deg,#ef4444,#e11d48);color:white}"
        ".pill{display:inline-block;background:#eef2ff;color:#4338ca;padding:7px 12px;border-radius:999px;font-size:12px;font-weight:700}#m{min-height:24px;color:#64748b;font-size:13px;margin:8px 0 12px}"
        ".tablewrap{overflow:auto;border:1px solid #e2e8f0;border-radius:12px}table{width:100%;border-collapse:collapse;min-width:720px}td,th{text-align:left;padding:12px 14px;border-bottom:1px solid #e8edf5;vertical-align:top}th{background:#f8fafc;color:#475569;font-size:12px;text-transform:uppercase;letter-spacing:.06em}tbody tr:hover{background:#f8faff}tbody tr:last-child td{border-bottom:0}td:first-child{white-space:nowrap;color:#475569;font-variant-numeric:tabular-nums}"
        ".overlay{display:none;position:fixed;inset:0;background:#0f172ab8;align-items:center;justify-content:center;padding:18px;z-index:5}.dialog{width:100%;max-width:410px;background:white;border-radius:18px;padding:24px;box-shadow:0 25px 80px #0005}.dialog h2{margin:0 0 8px}.dialog p{color:#64748b;font-size:14px;line-height:1.5}.field{display:block;margin:14px 0;color:#334155;font-size:13px;font-weight:700}.field input{display:block;width:100%;margin-top:6px;padding:11px;border:1px solid #cbd5e1;border-radius:9px;font-size:15px}.actions{display:flex;justify-content:flex-end;gap:9px;margin-top:18px}.cancel{background:#e2e8f0;color:#334155}.err{color:#be123c!important;min-height:18px}"
        ".passwrap{position:relative;display:block}.passwrap input{padding-right:72px}.eye{position:absolute;right:7px;top:7px;height:31px;border:0;border-radius:7px;padding:0 9px;background:#eef2ff;color:#4338ca;font-weight:700;cursor:pointer}.forgot{margin-top:8px;border:0;background:none;color:#4338ca;text-decoration:underline;cursor:pointer;padding:0}"
        "@media(max-width:600px){body{padding:12px}.c{padding:18px;border-radius:14px}.title{font-size:22px}}"
        "</style></head><body><main class=c><header class=head><div><h1 class=title>Event Log</h1><p class=sub>System activity, outlet changes, and audit history</p></div><span class=pill>SECURITY AUDIT</span></header>"
        "<nav class=tools><button class='btn nav' onclick=go(-1)>← Newer</button><button class='btn nav' onclick=go(1)>Older →</button>"
        "<button class='btn csv' onclick=csv()>Download CSV</button><button class='btn danger' onclick=openClear()>Clear Log</button></nav>"
        "<div id=m>Loading event history…</div><div class=tablewrap><table><thead><tr><th>Date and time</th><th>Event</th><th>What happened / account</th><th>Outlet</th></tr></thead>"
        "<tbody id=t></tbody></table></div></main>"
        "<div id=overlay class=overlay><section class=dialog role=dialog aria-modal=true aria-labelledby=dlgtitle><h2 id=dlgtitle>Confirm log deletion</h2>"
        "<p>This permanently erases the event history. Re-enter the configured PDU account credentials. The account name and current RTC timestamp will be recorded; the password will not be stored.</p>"
        "<form id=clearForm>"
        "<div id=normalFields><label class=field>Username<input name=username maxlength=20 autocomplete=username></label>"
        "<label class=field>Password<span class=passwrap><input name=password type=password maxlength=20 autocomplete=current-password><button type=button class=eye onclick=toggleEye(this)>Show</button></span></label><button type=button class=forgot onclick=showReset()>Forgot log-clear password?</button></div>"
        "<div id=setupFields style=display:none><label class=field>New log-clear Username<input name=new_username maxlength=20 autocomplete=username></label>"
        "<label class=field>New Password<span class=passwrap><input name=new_password type=password maxlength=20 autocomplete=new-password><button type=button class=eye onclick=toggleEye(this)>Show</button></span></label>"
        "<label class=field>Confirm Password<span class=passwrap><input name=new_password2 type=password maxlength=20 autocomplete=new-password><button type=button class=eye onclick=toggleEye(this)>Show</button></span></label></div>"
        "<div id=resetFields style=display:none><label class=field>Device Username<input name=device_username maxlength=20 autocomplete=username></label>"
        "<label class=field>Device Password<span class=passwrap><input name=device_password type=password maxlength=20 autocomplete=current-password><button type=button class=eye onclick=toggleEye(this)>Show</button></span></label></div>"
        "<div id=clearErr class=err></div><div class=actions><button type=button class='btn cancel' onclick=closeClear()>Cancel</button><button class='btn danger' type=submit>Verify &amp; clear</button></div></form></section></div><script>");
    WEB_PUTS(pReq,
        "var p=0,more=0,busy=0,N=['','Power up','Outlet ON','Outlet OFF','Overload protection','Protection reset',"
        "'Scheduled outlet ON','Scheduled outlet OFF','Threshold updated','Outlet name updated','Schedule saved','Clock updated',"
        "'All outlets ON','All outlets OFF','Controller link lost','Controller link restored','Log cleared','Schedule cancelled'];"
        "function G(i){return document.getElementById(i)}"
        "function z(n){return (n<10?'0':'')+n}"
        "function detail(r){var e=r[6],v=r[8],o=r[7];"
        "if(e===3&&v===1)return 'Overload detected: safety protection switched this outlet OFF. Reduce the load before turning it back ON.';"
        "if(e===3)return 'Outlet switched OFF. Check the dashboard for the current outlet status and any protection warning.';"
        "if(e===2)return 'Outlet switched ON by a user or control command.';"
        "if(e===4)return 'Overload/current protection tripped. The affected outlet may have been shut OFF to protect the PDU.';"
        "if(e===5)return 'The overload/current protection condition cleared.';"
        "if(e===6)return 'The daily schedule turned this outlet ON.';"
        "if(e===7)return 'The daily schedule turned this outlet OFF.';"
        "if(e===10)return 'A daily schedule was saved or updated for this outlet.';"
        "if(e===17)return 'The selected daily schedule was cancelled; it will no longer run.';"
        "if(e===8)return 'Outlet power threshold was changed.';"
        "if(e===9)return 'Outlet display name was changed.';"
        "if(e===1)return 'The PDU controller started.';"
        "if(e===11)return 'The PDU clock was updated.';"
        "if(e===12)return 'A command requested all outlets ON.';"
        "if(e===13)return 'A command requested all outlets OFF.';"
        "if(e===14)return 'Communication with the PDU controller was lost; displayed status may be stale.';"
        "if(e===15)return 'Communication with the PDU controller has resumed.';"
        "if(e===16)return 'The event history was erased by account '+(r[9]||'unknown')+'.';return 'Recorded system event.'}"
        "function row(r){return [r[1]?z(r[2])+'-'+z(r[1])+'-'+(2000+r[0])+' '+z(r[3])+':'+z(r[4])+':'+z(r[5]):'Time unavailable when event was recorded',"
        "N[r[6]]||r[6],detail(r),r[7]||'-']}"
        "function csvCell(v){return '\"'+String(v).replace(/\"/g,'\"\"')+'\"'}"
        "function go(d){if(busy)return;var q=p+d;if(q<0||(d>0&&!more))return;p=q;load()}"
        "async function csv(){if(busy)return;busy=1;G('m').textContent='Preparing CSV download…';"
        "try{var all=[],page=0,j;do{j=await get(page);if(!j||!Array.isArray(j.r))throw new Error('Invalid log response');all=all.concat(j.r);page++}while(j.more&&page<164);"
        "var lines=['Date and time,Event,What happened / account,Outlet'];all.forEach(function(r){lines.push(row(r).map(csvCell).join(','))});"
        "var a=document.createElement('a');a.href=URL.createObjectURL(new Blob(['\\uFEFF'+lines.join('\\r\\n')],{type:'text/csv;charset=utf-8'}));a.download='event-log.csv';a.click();URL.revokeObjectURL(a.href);"
        "G('m').textContent='CSV downloaded — '+all.length+' records'}catch(e){G('m').textContent=e.message||'CSV download failed'}finally{busy=0}}"
        "async function get(n){"
        "  var timeout=new Promise(function(_,reject){setTimeout(function(){reject(new Error('Log request timed out'))},8000)});"
        "  var request=fetch('/get_log?page='+n+'&t='+Date.now(),{cache:'no-store'}).then(function(r){if(!r.ok)throw new Error('HTTP '+r.status);return r.json()});"
        "  return Promise.race([request,timeout]);"
        "}"
        "async function load(){if(busy)return;busy=1;G('m').textContent='Loading event history…';try{var j=await get(p);if(!j||!Array.isArray(j.r))throw new Error('Invalid log response');more=j.more;"
        "G('t').innerHTML=(!j.r||j.r.length===0)?'<tr><td colspan=4 style=\"text-align:center;color:#64748b;padding:32px\">No event records</td></tr>':j.r.map(function(r){return '<tr><td>'+row(r).join('<td>')}).join('');"
        "G('m').textContent=j.off?'Logging disabled: log area is not blank. Use Clear Log.':'Page '+(p+1)+' — '+j.r.length+' records'}"
        "catch(e){G('t').innerHTML='<tr><td colspan=4 style=\"text-align:center;color:#be123c;padding:32px\">Unable to load event log</td></tr>';G('m').textContent=e.message||'Could not read the log'}finally{busy=0}}");
    WEB_PUTS(pReq,
        "load();"
        "var clearMode='normal';"
        "function toggleEye(btn){var i=btn.parentNode.querySelector('input');i.type=i.type==='password'?'text':'password';btn.textContent=i.type==='password'?'Show':'Hide'}"
        "function showReset(){clearMode='reset';G('normalFields').style.display='none';G('setupFields').style.display='none';G('resetFields').style.display='block';G('clearErr').textContent='Verify the current PDU account to reset log-clear credentials.'}"
        "function closeClear(){G('overlay').style.display='none'}"
        "async function openClear(){G('clearErr').textContent='';G('clearForm').reset();clearMode='normal';G('normalFields').style.display='block';G('setupFields').style.display='none';G('resetFields').style.display='none';G('overlay').style.display='flex';"
        "try{var r=await fetch('/log_clear',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'action=status',cache:'no-store'});var j=await r.json();"
        "if(j.status==='NO_ACCOUNT'){clearMode='setup';G('normalFields').style.display='none';G('setupFields').style.display='block';G('clearErr').textContent='Create a log-clear username and password.'}else{G('clearErr').textContent=''}}"
        "catch(e){G('clearErr').textContent='Could not read account status.'}G('overlay').querySelector('input').focus();}"
        "var cf=G('clearForm');if(cf)cf.addEventListener('submit',async function(ev){ev.preventDefault();var b=this.querySelector('button[type=submit]');b.disabled=true;b.textContent='Checking…';G('clearErr').textContent='';"
        "try{var a=Object.fromEntries(new FormData(this));if(clearMode==='setup')a={action:'set',username:a.new_username,password:a.new_password,password2:a.new_password2,confirm:'1'};"
        "else if(clearMode==='reset')a.action='reset';else a.confirm='1';"
        "var r=await fetch('/log_clear',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:new URLSearchParams(a),cache:'no-store'}),j=await r.json();"
        "if(j.status==='OK'){G('overlay').style.display='none';location.reload()}else G('clearErr').textContent=j.status==='AUTH'?'Authentication failed.':j.status==='NO_ACCOUNT'?'No account found.':j.status}"
        "catch(e){G('clearErr').textContent=e.message||'Log request failed.'}finally{b.disabled=false;b.textContent='Verify &amp; clear'}});"
        "</script></body></html>");
    return SUCCESS;
}

static uint8 audit_name_safe(const char *name)
{
    uint8 i;
    if (name == 0 || name[0] == '\0' || strlen(name) > SAL_FLSH_USR_USERNAME_LEN) return 0;
    for (i = 0; name[i] != '\0'; i++)
        if (!((name[i] >= 'a' && name[i] <= 'z') || (name[i] >= 'A' && name[i] <= 'Z') ||
              (name[i] >= '0' && name[i] <= '9') || name[i] == '_' || name[i] == '-' || name[i] == '.')) return 0;
    return 1;
}

static void audit_store(const char *name)
{
    uint8 i;
    FLASH_ERASE_SECTOR(PDU_LOG_AUDIT_START);
    memset(rec, 0, sizeof(rec));
    for (i = 0; i < 16; i++) rec[i] = (name[i] != '\0') ? (uint8)name[i] : 0;
    FLASH_WRITE(PDU_LOG_AUDIT_START, rec, 16);
    memset(rec, 0, sizeof(rec));
    rec[0] = 0xA6;
    FLASH_WRITE(PDU_LOG_AUDIT_START + 16UL, rec, 16);
}

static void audit_write_json(struct http_request_s *pReq)
{
    uint8 i, c;
    FLASH_READ(PDU_LOG_AUDIT_START + 16UL, rec, 16);
    if (rec[0] != 0xA6) return;
    FLASH_READ(PDU_LOG_AUDIT_START, rec, 16);
    for (i = 0; i < 16; i++)
    {
        c = rec[i];
        if (c == 0) break;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')
            WEB_PRINTF(pReq, "%c", c);
    }
}

static uint8 clear_account_load(uint8 *username, uint8 *password)
{
    uint8 i;
    memset(username, 0, SAL_FLSH_USR_USERNAME_LEN + 1);
    memset(password, 0, SAL_FLSH_USR_PASSWORD_LEN + 1);

    FLASH_READ(PDU_LOG_CRED_START + 32UL, rec, 16);
    if (rec[10] != 'P' || rec[11] != 'D' || rec[12] != 'U' || rec[13] != '1') return 0;

    FLASH_READ(PDU_LOG_CRED_START, rec, 16);
    for (i = 0; i < 16; i++) username[i] = rec[i];
    FLASH_READ(PDU_LOG_CRED_START + 16UL, rec, 16);
    for (i = 0; i < 4; i++) username[16 + i] = rec[i];
    for (i = 0; i < 12; i++) password[i] = rec[4 + i];
    FLASH_READ(PDU_LOG_CRED_START + 32UL, rec, 16);
    for (i = 0; i < 8; i++) password[12 + i] = rec[i];

    username[SAL_FLSH_USR_USERNAME_LEN] = '\0';
    password[SAL_FLSH_USR_PASSWORD_LEN] = '\0';
    return (username[0] != '\0' && password[0] != '\0') ? 1 : 0;
}

static void clear_account_store(const uint8 *username, const uint8 *password)
{
    uint8 i;
    FLASH_ERASE_SECTOR(PDU_LOG_CRED_START);
    memset(rec, 0, sizeof(rec));
    for (i = 0; i < 16; i++) rec[i] = username[i];
    FLASH_WRITE(PDU_LOG_CRED_START, rec, 16);

    memset(rec, 0, sizeof(rec));
    for (i = 0; i < 4; i++) rec[i] = username[16 + i];
    for (i = 0; i < 12; i++) rec[4 + i] = password[i];
    FLASH_WRITE(PDU_LOG_CRED_START + 16UL, rec, 16);

    memset(rec, 0, sizeof(rec));
    for (i = 0; i < 8; i++) rec[i] = password[12 + i];
    rec[10] = 'P'; rec[11] = 'D'; rec[12] = 'U'; rec[13] = '1';
    FLASH_WRITE(PDU_LOG_CRED_START + 32UL, rec, 16);
}

static void clear_account_delete(void)
{
    FLASH_ERASE_SECTOR(PDU_LOG_CRED_START);
}