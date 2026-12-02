/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: ISC
 */

/**
 * DOC: wlan_hdd_wondertap.h
 *
 * WLAN Host Device Driver file for wondertap functionality.
 *
 */
#if !defined(WLAN_HDD_WONDERTAP_H)
#define WLAN_HDD_WONDERTAP_H

#include <qdf_event.h>

#ifdef DRIVER_PASSTHRU_MODE
#include <qdf_wondertap.h>

#define WLAN_WONDERTAP_VDEV_OP_TIMEOUT_MS 10000

/**
 * struct hdd_wondertap_context - hdd wondertap context
 * @hdd_ctx: global hdd context
 * @wt_adapter: pointer to wondertap adapter
 * @wondertap_vdev_event: wondertap vdev event
 * @wondertap_wakelock: wondertap wakelock
 * @wondertap_rtpm_lock: wondertap rtpm lock
 * @is_frame_filter_set: is frame filter configured
 * @frame_filter: frame filter value
 * @magic: handle for external entity
 * @vdev_id: active vdev id for event synchronization
 * @vdev_is_up: whether passthru vdev is up
 */
struct hdd_wondertap_context {
	struct hdd_context *hdd_ctx;
	struct hdd_adapter *wt_adapter;
	qdf_event_t wondertap_vdev_event;
	qdf_wake_lock_t wondertap_wakelock;
	qdf_runtime_lock_t wondertap_rtpm_lock;
	bool is_frame_filter_set;
	uint8_t frame_filter;
	uint64_t magic;
	uint8_t vdev_id;
	bool vdev_is_up;
};

int wlan_hdd_wondertap_register_ops(struct device *dev);
void wlan_hdd_wondertap_unregister_ops(struct device *dev, bool force_cleanup);
void hdd_sme_passthrough_mode_callback(uint8_t vdev_id, bool is_up);
#if defined(CONFIG_WONDER_SUPPORT)
struct hdd_adapter;
void wlan_hdd_wondertap_aux_pre_stop(struct hdd_adapter *adapter);
#else
struct hdd_adapter;
static inline void wlan_hdd_wondertap_aux_pre_stop(struct hdd_adapter *adapter)
{
}
#endif
#else
static inline int wlan_hdd_wondertap_register_ops(struct device *dev)
{
	return 0;
}

static inline
void wlan_hdd_wondertap_unregister_ops(struct device *dev, bool force_cleanup)
{
}

static inline
void hdd_sme_passthrough_mode_callback(uint8_t vdev_id, bool is_up)
{
}

struct hdd_adapter;
static inline void wlan_hdd_wondertap_aux_pre_stop(struct hdd_adapter *adapter)
{
}
#endif /* DRIVER_PASSTHRU_MODE */
#endif /* WLAN_HDD_WONDERTAP_H */
