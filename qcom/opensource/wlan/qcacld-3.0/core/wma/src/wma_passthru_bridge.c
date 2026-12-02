// SPDX-License-Identifier: ISC
/*
 * NDI WMI RAW TX and RX MAC filter bridge for PASSTHRU/WonderTap mode.
 */

#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/workqueue.h>
#include <linux/wait.h>
#include <linux/slab.h>
#include <linux/skbuff.h>
#include <linux/ieee80211.h>
#include <linux/etherdevice.h>
#include "cds_api.h"
#include "cds_packet.h"
#include "wma.h"
#include "wma_internal.h"
#include "wma_passthru_bridge.h"
#include "wmi_unified_p2p_api.h"
#include "wlan_p2p_public_struct.h"
#include "wlan_mgmt_txrx_utils_api.h"
#include "wlan_objmgr_vdev_obj.h"
#include "wlan_objmgr_peer_obj.h"
#include "wlan_objmgr_pdev_obj.h"
#include "wlan_vdev_mlme_api.h"

#if defined(DRIVER_PASSTHRU_MODE) && defined(CONFIG_WONDER_SUPPORT)

#define PASSTHRU_BRIDGE_MAX_PENDING 64
#define PASSTHRU_BRIDGE_DRAIN_MS 3000
#define PASSTHRU_AWDL_MAX_FRAME_LEN 2304

static bool passthru_wmi_raw_tx = true;
module_param(passthru_wmi_raw_tx, bool, 0644);
MODULE_PARM_DESC(passthru_wmi_raw_tx,
		 "Route NDI AWDL MGMT and QoS Data frames over WMI RAW TX");

static unsigned int passthru_awdl_rate_mbps = 6;
module_param(passthru_awdl_rate_mbps, uint, 0644);
MODULE_PARM_DESC(passthru_awdl_rate_mbps,
		 "OFDM rate in Mbps for NDI AWDL WMI RAW TX (default 6)");

static unsigned int passthru_awdl_retry_limit = 3;
module_param(passthru_awdl_retry_limit, uint, 0644);
MODULE_PARM_DESC(passthru_awdl_retry_limit,
		 "Retry limit (1..7) for NDI AWDL WMI RAW QoS Data TX");

static bool passthru_rx_mac_filter = true;
module_param(passthru_rx_mac_filter, bool, 0644);
MODULE_PARM_DESC(passthru_rx_mac_filter,
		 "Program WMI RX MAC address filter for NDI passthru vdev");

struct pas_bridge_item {
	struct list_head list;
	struct sk_buff *skb;
	struct wlan_objmgr_vdev *vdev;
	uint16_t rtlen;
	uint16_t freq;
};

static DEFINE_MUTEX(pas_bridge_lifecycle);
static DEFINE_SPINLOCK(pas_bridge_lock);
static LIST_HEAD(pas_bridge_queue);
static DECLARE_WAIT_QUEUE_HEAD(pas_bridge_wait);
static struct workqueue_struct *pas_bridge_wq;
static uint8_t pas_bridge_vdev_id = WLAN_INVALID_VDEV_ID;
static uint16_t pas_bridge_freq;
static bool pas_bridge_accepting;
static atomic_t pas_bridge_pending = ATOMIC_INIT(0);

static DEFINE_SPINLOCK(pas_rx_filter_lock);
static struct wlan_objmgr_psoc *pas_rx_filter_psoc;
static uint8_t pas_rx_filter_vdev_id = WLAN_INVALID_VDEV_ID;
static uint16_t pas_rx_filter_freq;
static uint8_t pas_rx_filter_mac[QDF_MAC_ADDR_SIZE];
static bool pas_rx_filter_armed;

static void pas_bridge_worker(struct work_struct *work);
static DECLARE_WORK(pas_bridge_work, pas_bridge_worker);

static enum rateid pas_bridge_rate_id(void)
{
	switch (READ_ONCE(passthru_awdl_rate_mbps)) {
	case 9:
		return RATEID_9MBPS;
	case 12:
		return RATEID_12MBPS;
	case 18:
		return RATEID_18MBPS;
	case 24:
		return RATEID_24MBPS;
	case 36:
		return RATEID_36MBPS;
	case 48:
		return RATEID_48MBPS;
	case 54:
		return RATEID_54MBPS;
	default:
		return RATEID_6MBPS;
	}
}

bool wma_passthru_bridge_is_ndi(uint8_t vdev_id)
{
	tp_wma_handle wma = cds_get_context(QDF_MODULE_ID_WMA);

	return wma && vdev_id < wma->max_bssid &&
	       wma->interfaces[vdev_id].type == WMI_VDEV_TYPE_NDI;
}

static int pas_rx_filter_apply(tp_wma_handle wma, uint8_t vdev_id,
			       const uint8_t *mac, uint32_t freq, bool set)
{
	struct p2p_set_mac_filter param = {0};
	QDF_STATUS status;
	unsigned long flags;

	if (!wma || !wma->wmi_handle || !wma->psoc)
		return -EIO;

	param.vdev_id = vdev_id;
	param.freq = freq;
	param.set = set;
	qdf_mem_copy(param.mac, mac, QDF_MAC_ADDR_SIZE);

	status = wmi_send_set_mac_addr_rx_filter_cmd(wma->wmi_handle, &param);
	if (QDF_IS_STATUS_ERROR(status)) {
		wma_err("passthru rx filter set=%u vdev=%u freq=%u failed:%d",
			set, vdev_id, freq, status);
		return qdf_status_to_os_return(status);
	}

	spin_lock_irqsave(&pas_rx_filter_lock, flags);
	if (set) {
		pas_rx_filter_psoc = wma->psoc;
		pas_rx_filter_vdev_id = vdev_id;
		pas_rx_filter_freq = freq;
		qdf_mem_copy(pas_rx_filter_mac, mac, QDF_MAC_ADDR_SIZE);
		pas_rx_filter_armed = true;
	} else if (pas_rx_filter_vdev_id == vdev_id) {
		pas_rx_filter_armed = false;
		pas_rx_filter_vdev_id = WLAN_INVALID_VDEV_ID;
		pas_rx_filter_freq = 0;
		pas_rx_filter_psoc = NULL;
	}
	spin_unlock_irqrestore(&pas_rx_filter_lock, flags);

	return 0;
}

bool wma_passthru_rx_filter_event(struct wlan_objmgr_psoc *psoc,
				  uint32_t vdev_id, uint32_t status)
{
	unsigned long flags;
	bool owned;

	spin_lock_irqsave(&pas_rx_filter_lock, flags);
	owned = pas_rx_filter_armed && psoc == pas_rx_filter_psoc &&
		vdev_id == pas_rx_filter_vdev_id;
	spin_unlock_irqrestore(&pas_rx_filter_lock, flags);

	if (owned)
		wma_debug("passthru rx mac filter reply vdev=%u status=%u",
			  vdev_id, status);

	return owned;
}

static QDF_STATUS pas_bridge_tx_complete(void *context, qdf_nbuf_t buf,
					 uint32_t status, void *params)
{
	cds_packet_free(buf);
	if (atomic_dec_and_test(&pas_bridge_pending))
		wake_up_all(&pas_bridge_wait);

	return QDF_STATUS_SUCCESS;
}

static void pas_bridge_item_free(struct pas_bridge_item *item)
{
	if (!item)
		return;

	if (item->skb)
		dev_kfree_skb_any(item->skb);
	if (item->vdev)
		wlan_objmgr_vdev_release_ref(item->vdev, WLAN_MGMT_NB_ID);
	kfree(item);
}

static void pas_bridge_worker(struct work_struct *work)
{
	for (;;) {
		struct pas_bridge_item *item = NULL;
		tp_wma_handle wma;
		struct wlan_objmgr_peer *peer;
		struct wmi_mgmt_params mgmt = {0};
		uint8_t *pdata = NULL;
		void *pbuf = NULL;
		qdf_nbuf_t buf;
		uint16_t len;
		uint8_t vdev_id;
		unsigned long flags;
		QDF_STATUS status;

		spin_lock_irqsave(&pas_bridge_lock, flags);
		if (!list_empty(&pas_bridge_queue)) {
			item = list_first_entry(&pas_bridge_queue,
						struct pas_bridge_item, list);
			list_del(&item->list);
		}
		spin_unlock_irqrestore(&pas_bridge_lock, flags);

		if (!item)
			break;

		wma = cds_get_context(QDF_MODULE_ID_WMA);
		if (!wma || !wma->psoc || !wma->pdev ||
		    item->skb->len <= item->rtlen)
			goto drop_item;

		len = item->skb->len - item->rtlen;
		vdev_id = wlan_vdev_get_id(item->vdev);

		if (QDF_IS_STATUS_ERROR(cds_packet_alloc(len,
							 (void **)&pdata,
							 &pbuf)))
			goto drop_item;

		buf = (qdf_nbuf_t)pbuf;
		if (skb_copy_bits(item->skb, item->rtlen, pdata, len)) {
			cds_packet_free(buf);
			goto drop_item;
		}

		peer = wlan_objmgr_get_peer(wma->psoc,
					    wlan_objmgr_pdev_get_pdev_id(wma->pdev),
					    wlan_vdev_mlme_get_macaddr(item->vdev),
					    WLAN_MGMT_NB_ID);
		if (!peer || wlan_peer_get_vdev(peer) != item->vdev) {
			if (peer)
				wlan_objmgr_peer_release_ref(peer,
							     WLAN_MGMT_NB_ID);
			cds_packet_free(buf);
			goto drop_item;
		}

		mgmt.tx_frame = buf;
		mgmt.frm_len = len;
		mgmt.vdev_id = vdev_id;
		mgmt.pdata = pdata;
		mgmt.chanfreq = (pdata[0] == 0xd0) ? item->freq : 0;
		mgmt.qdf_ctx = cds_get_context(QDF_MODULE_ID_QDF_DEVICE);
		mgmt.use_6mbps = item->freq > 3000;
		mgmt.tx_type = GENERIC_NODOWLOAD_ACK_COMP_INDEX;
		mgmt.tx_params_valid = true;

		if (pdata[0] == 0x88 && pdata[1] == 0x00) {
			wma_update_tx_send_params(&mgmt.tx_param,
						  pas_bridge_rate_id());
			mgmt.tx_param.frame_type = WMA_TX_SEND_DATA_TYPE;
			mgmt.tx_param.retry_limit =
				clamp_t(uint8_t,
					READ_ONCE(passthru_awdl_retry_limit),
					1, 7);
			mgmt.tx_param.bw_mask = BIT(2);
		} else {
			wma_update_tx_send_params(&mgmt.tx_param, RATEID_6MBPS);
		}

		status = wlan_mgmt_txrx_mgmt_frame_tx(peer, wma->mac_context,
						      buf, NULL,
						      pas_bridge_tx_complete,
						      WLAN_UMAC_COMP_MLME,
						      &mgmt);
		wlan_objmgr_peer_release_ref(peer, WLAN_MGMT_NB_ID);
		if (QDF_IS_STATUS_ERROR(status)) {
			cds_packet_free(buf);
			goto drop_item;
		}

		consume_skb(item->skb);
		item->skb = NULL;
		pas_bridge_item_free(item);
		continue;

drop_item:
		pas_bridge_item_free(item);
		if (atomic_dec_and_test(&pas_bridge_pending))
			wake_up_all(&pas_bridge_wait);
	}
}

int wma_passthru_bridge_start(struct wlan_objmgr_vdev *vdev, uint16_t freq)
{
	struct workqueue_struct *wq;
	tp_wma_handle wma;
	uint8_t vdev_id;
	const uint8_t *mac;
	unsigned long flags;

	if (!vdev)
		return -EINVAL;

	vdev_id = wlan_vdev_get_id(vdev);
	if (!wma_passthru_bridge_is_ndi(vdev_id))
		return 0;

	mutex_lock(&pas_bridge_lifecycle);
	if (pas_bridge_wq) {
		mutex_unlock(&pas_bridge_lifecycle);
		return -EBUSY;
	}

	wq = alloc_ordered_workqueue("pas_wmi_tx", WQ_HIGHPRI | WQ_MEM_RECLAIM);
	if (!wq) {
		mutex_unlock(&pas_bridge_lifecycle);
		return -ENOMEM;
	}

	spin_lock_irqsave(&pas_bridge_lock, flags);
	pas_bridge_wq = wq;
	pas_bridge_vdev_id = vdev_id;
	pas_bridge_freq = freq;
	pas_bridge_accepting = true;
	spin_unlock_irqrestore(&pas_bridge_lock, flags);

	wma = cds_get_context(QDF_MODULE_ID_WMA);
	mac = wlan_vdev_mlme_get_macaddr(vdev);
	if (wma && READ_ONCE(passthru_rx_mac_filter) && mac &&
	    is_valid_ether_addr(mac))
		pas_rx_filter_apply(wma, vdev_id, mac, freq, true);

	mutex_unlock(&pas_bridge_lifecycle);
	return 0;
}

int wma_passthru_bridge_set_freq(struct wlan_objmgr_vdev *vdev, uint16_t freq)
{
	tp_wma_handle wma;
	uint8_t vdev_id;
	const uint8_t *mac;
	bool was_armed = false;
	uint16_t old_freq = 0;
	uint8_t old_mac[QDF_MAC_ADDR_SIZE] = {0};
	unsigned long flags;

	if (!vdev)
		return -EINVAL;

	vdev_id = wlan_vdev_get_id(vdev);
	mutex_lock(&pas_bridge_lifecycle);
	if (!pas_bridge_wq || pas_bridge_vdev_id != vdev_id) {
		mutex_unlock(&pas_bridge_lifecycle);
		return 0;
	}

	spin_lock_irqsave(&pas_bridge_lock, flags);
	pas_bridge_freq = freq;
	spin_unlock_irqrestore(&pas_bridge_lock, flags);

	wma = cds_get_context(QDF_MODULE_ID_WMA);
	if (wma && READ_ONCE(passthru_rx_mac_filter)) {
		spin_lock_irqsave(&pas_rx_filter_lock, flags);
		if (pas_rx_filter_armed && pas_rx_filter_vdev_id == vdev_id) {
			was_armed = true;
			old_freq = pas_rx_filter_freq;
			qdf_mem_copy(old_mac, pas_rx_filter_mac,
				     QDF_MAC_ADDR_SIZE);
		}
		spin_unlock_irqrestore(&pas_rx_filter_lock, flags);

		if (was_armed && old_freq != freq)
			pas_rx_filter_apply(wma, vdev_id, old_mac, old_freq,
					    false);

		mac = wlan_vdev_mlme_get_macaddr(vdev);
		if ((!was_armed || old_freq != freq) && mac &&
		    is_valid_ether_addr(mac))
			pas_rx_filter_apply(wma, vdev_id, mac, freq, true);
	}

	mutex_unlock(&pas_bridge_lifecycle);
	return 0;
}

void wma_passthru_bridge_stop(uint8_t vdev_id)
{
	struct workqueue_struct *wq = NULL;
	struct pas_bridge_item *item, *tmp;
	LIST_HEAD(local_list);
	tp_wma_handle wma;
	bool clear_filter = false;
	uint16_t filter_freq = 0;
	uint8_t filter_mac[QDF_MAC_ADDR_SIZE] = {0};
	unsigned long flags;

	mutex_lock(&pas_bridge_lifecycle);
	spin_lock_irqsave(&pas_bridge_lock, flags);
	if (pas_bridge_vdev_id != vdev_id) {
		spin_unlock_irqrestore(&pas_bridge_lock, flags);
		mutex_unlock(&pas_bridge_lifecycle);
		return;
	}
	pas_bridge_accepting = false;
	list_splice_init(&pas_bridge_queue, &local_list);
	wq = pas_bridge_wq;
	spin_unlock_irqrestore(&pas_bridge_lock, flags);

	list_for_each_entry_safe(item, tmp, &local_list, list) {
		list_del(&item->list);
		pas_bridge_item_free(item);
		if (atomic_dec_and_test(&pas_bridge_pending))
			wake_up_all(&pas_bridge_wait);
	}

	if (wq)
		flush_workqueue(wq);

	if (!wait_event_timeout(pas_bridge_wait,
				atomic_read(&pas_bridge_pending) == 0,
				msecs_to_jiffies(PASSTHRU_BRIDGE_DRAIN_MS)))
		wma_err("passthru bridge drain timeout vdev=%u pending=%d",
			vdev_id, atomic_read(&pas_bridge_pending));

	spin_lock_irqsave(&pas_rx_filter_lock, flags);
	if (pas_rx_filter_armed && pas_rx_filter_vdev_id == vdev_id) {
		clear_filter = true;
		filter_freq = pas_rx_filter_freq;
		qdf_mem_copy(filter_mac, pas_rx_filter_mac, QDF_MAC_ADDR_SIZE);
	}
	spin_unlock_irqrestore(&pas_rx_filter_lock, flags);

	if (clear_filter) {
		wma = cds_get_context(QDF_MODULE_ID_WMA);
		if (wma)
			pas_rx_filter_apply(wma, vdev_id, filter_mac,
					    filter_freq, false);
	}

	spin_lock_irqsave(&pas_bridge_lock, flags);
	pas_bridge_wq = NULL;
	pas_bridge_vdev_id = WLAN_INVALID_VDEV_ID;
	pas_bridge_freq = 0;
	spin_unlock_irqrestore(&pas_bridge_lock, flags);

	if (wq)
		destroy_workqueue(wq);

	mutex_unlock(&pas_bridge_lifecycle);
}

bool wma_passthru_bridge_xmit(struct sk_buff *skb, struct wlan_objmgr_vdev *vdev)
{
	static const uint8_t awdl_llc[8] = {
		0xaa, 0xaa, 0x03, 0x00, 0x17, 0xf2, 0x08, 0x00
	};
	struct pas_bridge_item *item;
	uint8_t rt[8], fcbytes[2], src[QDF_MAC_ADDR_SIZE], llc[8];
	uint16_t rtlen, fc, len;
	uint8_t vdev_id;
	const uint8_t *vdev_mac;
	unsigned long flags;

	if (!READ_ONCE(passthru_wmi_raw_tx) || !skb || !vdev)
		return false;

	vdev_id = wlan_vdev_get_id(vdev);
	if (!READ_ONCE(pas_bridge_accepting) ||
	    READ_ONCE(pas_bridge_vdev_id) != vdev_id)
		return false;

	if (skb_copy_bits(skb, 0, rt, sizeof(rt)))
		return false;

	rtlen = rt[2] | (rt[3] << 8);
	if (rt[0] || rtlen < 8 || rtlen + 24 > skb->len ||
	    skb_copy_bits(skb, rtlen, fcbytes, sizeof(fcbytes)))
		return false;

	fc = fcbytes[0] | (fcbytes[1] << 8);
	len = skb->len - rtlen;
	if (len > PASSTHRU_AWDL_MAX_FRAME_LEN)
		return false;

	if ((fc & IEEE80211_FCTL_FTYPE) == IEEE80211_FTYPE_MGMT) {
		if (fc != IEEE80211_STYPE_PROBE_REQ &&
		    !(fc == IEEE80211_STYPE_ACTION && len >= 25))
			return false;
	} else {
		if (fc != 0x0088 || len < 42 ||
		    skb_copy_bits(skb, rtlen + 26, llc, sizeof(llc)) ||
		    qdf_mem_cmp(llc, awdl_llc, sizeof(llc)))
			return false;
	}

	vdev_mac = wlan_vdev_mlme_get_macaddr(vdev);
	if (!vdev_mac ||
	    skb_copy_bits(skb, rtlen + 10, src, sizeof(src)) ||
	    qdf_mem_cmp(src, vdev_mac, sizeof(src)))
		return false;

	item = kzalloc(sizeof(*item), GFP_ATOMIC);
	if (!item) {
		dev_kfree_skb_any(skb);
		return true;
	}

	if (QDF_IS_STATUS_ERROR(wlan_objmgr_vdev_try_get_ref(vdev,
							     WLAN_MGMT_NB_ID))) {
		kfree(item);
		dev_kfree_skb_any(skb);
		return true;
	}

	spin_lock_irqsave(&pas_bridge_lock, flags);
	if (!pas_bridge_accepting || !pas_bridge_wq ||
	    pas_bridge_vdev_id != vdev_id ||
	    atomic_read(&pas_bridge_pending) >= PASSTHRU_BRIDGE_MAX_PENDING) {
		spin_unlock_irqrestore(&pas_bridge_lock, flags);
		wlan_objmgr_vdev_release_ref(vdev, WLAN_MGMT_NB_ID);
		kfree(item);
		dev_kfree_skb_any(skb);
		return true;
	}

	item->skb = skb;
	item->vdev = vdev;
	item->rtlen = rtlen;
	item->freq = pas_bridge_freq;
	atomic_inc(&pas_bridge_pending);
	list_add_tail(&item->list, &pas_bridge_queue);
	queue_work(pas_bridge_wq, &pas_bridge_work);
	spin_unlock_irqrestore(&pas_bridge_lock, flags);

	return true;
}

#endif /* DRIVER_PASSTHRU_MODE && CONFIG_WONDER_SUPPORT */
