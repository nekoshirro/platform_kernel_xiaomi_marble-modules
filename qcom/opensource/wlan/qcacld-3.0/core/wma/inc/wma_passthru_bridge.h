/* SPDX-License-Identifier: ISC */
/*
 * Copyright (c) 2026 The Linux Foundation / marble-6.6-awdl contributors
 */

#ifndef _WMA_PASSTHRU_BRIDGE_H_
#define _WMA_PASSTHRU_BRIDGE_H_

#include <linux/skbuff.h>
#include <qdf_types.h>

struct wlan_objmgr_psoc;
struct wlan_objmgr_vdev;

#if defined(DRIVER_PASSTHRU_MODE) && defined(CONFIG_WONDER_SUPPORT)
int wma_passthru_bridge_start(struct wlan_objmgr_vdev *vdev, uint16_t freq);
int wma_passthru_bridge_set_freq(struct wlan_objmgr_vdev *vdev, uint16_t freq);
void wma_passthru_bridge_stop(uint8_t vdev_id);
bool wma_passthru_bridge_is_ndi(uint8_t vdev_id);
bool wma_passthru_bridge_xmit(struct sk_buff *skb, struct wlan_objmgr_vdev *vdev);
bool wma_passthru_rx_filter_event(struct wlan_objmgr_psoc *psoc,
				  uint32_t vdev_id, uint32_t status);
#else
static inline int wma_passthru_bridge_start(struct wlan_objmgr_vdev *vdev,
					    uint16_t freq)
{
	return 0;
}

static inline int wma_passthru_bridge_set_freq(struct wlan_objmgr_vdev *vdev,
					       uint16_t freq)
{
	return 0;
}

static inline void wma_passthru_bridge_stop(uint8_t vdev_id)
{
}

static inline bool wma_passthru_bridge_is_ndi(uint8_t vdev_id)
{
	return false;
}

static inline bool wma_passthru_bridge_xmit(struct sk_buff *skb,
					    struct wlan_objmgr_vdev *vdev)
{
	return false;
}

static inline bool wma_passthru_rx_filter_event(struct wlan_objmgr_psoc *psoc,
						uint32_t vdev_id,
						uint32_t status)
{
	return false;
}
#endif

#endif /* _WMA_PASSTHRU_BRIDGE_H_ */
