#ifndef _RPROC_QCOM_H_STUB_
#define _RPROC_QCOM_H_STUB_
#include <linux/types.h>
static inline void trace_TP_PROTO_noop(void) {}
#define trace_TP_PROTO(...) do {} while (0)
#define trace_TP_PROTO_enabled() (false)
static inline void trace_rproc_qcom_event_noop(void) {}
#define trace_rproc_qcom_event(...) do {} while (0)
#define trace_rproc_qcom_event_enabled() (false)
#endif
