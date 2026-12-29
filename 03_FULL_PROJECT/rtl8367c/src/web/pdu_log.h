#ifndef __PDU_LOG_H__
#define __PDU_LOG_H__

#include <saltype.h>
#include <web/web_api.h>
#include <web/http_types.h>

/* 128 KB at 1856 KB: 32 sectors x 256 records x 16 bytes */
#define PDU_LOG_START     (1856UL * 1024UL)
#define PDU_LOG_SLOTS     8192
#define PDU_LOG_PER_SEC   256
#define PDU_LOG_AUDIT_START   (PDU_LOG_START + (PDU_LOG_SLOTS * 16UL))
#define PDU_LOG_AUDIT_SECTORS 1
#define PDU_LOG_CRED_START    (PDU_LOG_AUDIT_START + 4096UL)

enum {
    LOG_POWER_UP = 1, LOG_ON, LOG_OFF, LOG_OVERLOAD, LOG_TRIP_CLEAR,
    LOG_SCHED_ON, LOG_SCHED_OFF, LOG_THRESHOLD, LOG_NAME, LOG_SCHED_SET,
    LOG_TIME_SET, LOG_ALL_ON, LOG_ALL_OFF, LOG_LINK_LOST, LOG_LINK_OK,
    LOG_CLEARED, LOG_SCHED_CANCEL
};

extern void  pdu_log_add(uint8 ev, uint8 outlet, uint16 value);
extern void  pdu_log_poll(void);                   /* call often from the main loop */
extern void  pdu_log_status(const uint8 *line);    /* {"V":..} line */
extern void  pdu_log_rtc(const uint8 *line);       /* {"H":..} line */
extern void  pdu_log_clock_set(uint16 year, uint8 month, uint8 day,
                               uint8 hour, uint8 minute, uint8 second);
extern void  pdu_log_alarm(const uint8 *line);     /* {"ALARM_FIRED":..} line */

extern int32 get_log_page(struct http_request_s *pReq);   /* GET /log */
extern int32 get_log(struct http_request_s *pReq);        /* GET /get_log?page=N */
extern int32 log_clear(struct http_request_s *pReq);      /* POST /log_clear with re-auth */

#endif
