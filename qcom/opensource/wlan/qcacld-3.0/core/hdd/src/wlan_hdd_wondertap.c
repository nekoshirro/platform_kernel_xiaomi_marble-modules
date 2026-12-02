/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: ISC
 */

#include <linux/module.h>
#include <linux/spinlock.h>
#include <linux/if_ether.h>
#include <wlan_hdd_wondertap.h>
#include <wlan_hdd_main.h>
#include <wlan_hdd_tx_rx.h>
#include <wlan_hdd_bus_bandwidth.h>
#include <wlan_hdd_cfg80211.h>
#include <osif_psoc_sync.h>
#include <osif_vdev_sync.h>
#include <wlan_hdd_regulatory.h>
#include <wlan_hdd_power.h>
#include <wlan_hdd_object_manager.h>
#include <wlan_hdd_packet_filter_api.h>
#include <wlan_vdev_mgr_utils_api.h>
#include <wlan_reg_services_api.h>
#include <wlan_scan_ucfg_api.h>
#include <wlan_fwol_ucfg_api.h>
#include <wlan_mlme_ucfg_api.h>
#include <wlan_pkt_capture_ucfg_api.h>
#include <wma_api.h>
#include "wma_passthru_bridge.h"
#include "cds_api.h"
#include "cdp_txrx_ctrl.h"

static struct hdd_wondertap_context *g_wt_ctx;
static DEFINE_SPINLOCK(wt_event_lock);
static struct hdd_wondertap_context *wt_event_ctx;

#ifdef FEATURE_MONITOR_MODE_SUPPORT
static bool passthru_aux_monitor = true;
module_param(passthru_aux_monitor, bool, 0644);
MODULE_PARM_DESC(passthru_aux_monitor,
		 "Enable companion monitor RX bridge for NDI passthru mode");

static DEFINE_MUTEX(wt_aux_route_lock);
static struct hdd_adapter *wt_aux_adapter;
static struct net_device *wt_aux_target;
static struct packet_type wt_aux_tap;
static bool wt_aux_tap_registered;
static bool wt_aux_forward_enabled;

static int wt_aux_receive(struct sk_buff *skb, struct net_device *dev,
			  struct packet_type *pt, struct net_device *orig_dev)
{
	struct net_device *target = READ_ONCE(wt_aux_target);
	struct sk_buff *copy;
	uint8_t rt[8];
	uint16_t rtlen;

	if (skb->pkt_type == PACKET_OUTGOING)
		goto out;

	if (!target || !READ_ONCE(wt_aux_forward_enabled) ||
	    !netif_running(target) || skb_copy_bits(skb, 0, rt, sizeof(rt)))
		goto out;

	rtlen = rt[2] | (rt[3] << 8);
	if (rt[0] || rtlen < 8 || rtlen + 2 > skb->len)
		goto out;

	copy = skb_clone(skb, GFP_ATOMIC);
	if (!copy)
		goto out;

	copy->dev = target;
	copy->skb_iif = target->ifindex;
	copy->pkt_type = PACKET_HOST;
	copy->protocol = htons(ETH_P_802_2);
	skb_reset_mac_header(copy);
	netif_rx(copy);

out:
	consume_skb(skb);
	return NET_RX_SUCCESS;
}

static void wt_aux_route_stop_locked(void)
{
	WRITE_ONCE(wt_aux_forward_enabled, false);
	if (wt_aux_tap_registered) {
		dev_remove_pack(&wt_aux_tap);
		wt_aux_tap_registered = false;
		wt_aux_tap.dev = NULL;
	}
	if (wt_aux_target) {
		dev_put(wt_aux_target);
		wt_aux_target = NULL;
	}
}

void wlan_hdd_wondertap_aux_pre_stop(struct hdd_adapter *adapter)
{
	if (!adapter)
		return;

	mutex_lock(&wt_aux_route_lock);
	if (adapter == wt_aux_adapter || adapter->dev == wt_aux_target)
		wt_aux_route_stop_locked();
	if (adapter == wt_aux_adapter)
		wt_aux_adapter = NULL;
	mutex_unlock(&wt_aux_route_lock);
}

static void wlan_hdd_wondertap_aux_stop(struct hdd_context *hdd_ctx)
{
	struct hdd_adapter *mon;
	struct osif_vdev_sync *sync;

	mutex_lock(&wt_aux_route_lock);
	wt_aux_route_stop_locked();
	mon = wt_aux_adapter;
	wt_aux_adapter = NULL;
	mutex_unlock(&wt_aux_route_lock);

	if (!mon)
		return;

	ASSERT_RTNL();
	dev_close(mon->dev);
	if (osif_vdev_sync_trans_start_wait(mon->dev, &sync)) {
		hdd_warn("wt aux monitor sync wait failed");
		return;
	}

	hdd_stop_adapter(hdd_ctx, mon);
	osif_vdev_sync_unregister(mon->dev);
	osif_vdev_sync_wait_for_ops(sync);
	wlan_hdd_release_intf_addr(hdd_ctx, mon->mac_addr.bytes);
	hdd_deinit_adapter(hdd_ctx, mon, true);
	clear_bit(DEVICE_IFACE_OPENED, &mon->event_flags);
	hdd_close_adapter(hdd_ctx, mon, true);
	osif_vdev_sync_trans_stop(sync);
	osif_vdev_sync_destroy(sync);
}

static int wlan_hdd_wondertap_aux_start(struct hdd_context *hdd_ctx,
					struct hdd_adapter *parent,
					uint32_t freq)
{
	struct hdd_adapter_create_param create_params = {0};
	struct hdd_adapter *mon = NULL;
	struct osif_vdev_sync *sync;
	uint8_t *mac;
	int ret;

	if (!READ_ONCE(passthru_aux_monitor) ||
	    !wma_passthru_bridge_is_ndi(parent->vdev_id))
		return 0;

	ASSERT_RTNL();
	if (wt_aux_adapter)
		return 0;

	if (!ucfg_mlme_is_sta_mon_conc_supported(hdd_ctx->psoc) ||
	    ucfg_pkt_capture_get_mode(hdd_ctx->psoc) !=
	    PACKET_CAPTURE_MODE_DISABLE ||
	    QDF_IS_STATUS_ERROR(policy_mgr_check_mon_concurrency(hdd_ctx->psoc)) ||
	    !hdd_get_adapter(hdd_ctx, QDF_STA_MODE)) {
		hdd_info("wt aux monitor skipped: concurrency/pkt_capture unsupported");
		return 0;
	}

	ret = osif_vdev_sync_create_and_trans(hdd_ctx->parent_dev, &sync);
	if (ret)
		return 0;

	mac = wlan_hdd_get_intf_addr(hdd_ctx, QDF_MONITOR_MODE);
	if (!mac) {
		osif_vdev_sync_trans_stop(sync);
		osif_vdev_sync_destroy(sync);
		return 0;
	}

	create_params.is_add_virtual_iface = 1;
	mon = hdd_open_adapter(hdd_ctx, QDF_MONITOR_MODE, "wtmon%d", mac,
			       NET_NAME_UNKNOWN, true, &create_params);
	if (!mon) {
		wlan_hdd_release_intf_addr(hdd_ctx, mac);
		osif_vdev_sync_trans_stop(sync);
		osif_vdev_sync_destroy(sync);
		hdd_warn("wt aux monitor hdd_open_adapter failed");
		return 0;
	}

	osif_vdev_sync_register(mon->dev, sync);
	osif_vdev_sync_trans_stop(sync);

	mutex_lock(&wt_aux_route_lock);
	wt_aux_adapter = mon;
	mutex_unlock(&wt_aux_route_lock);

	ret = dev_open(mon->dev, NULL);
	if (ret)
		goto fail;

	ret = osif_vdev_sync_trans_start_wait(mon->dev, &sync);
	if (ret)
		goto fail;

	ret = wlan_hdd_set_mon_chan(mon, freq, CH_WIDTH_20MHZ);
	osif_vdev_sync_trans_stop(sync);
	if (ret)
		goto fail;

	mutex_lock(&wt_aux_route_lock);
	dev_hold(parent->dev);
	wt_aux_target = parent->dev;
	wt_aux_tap.type = htons(ETH_P_ALL);
	wt_aux_tap.dev = mon->dev;
	wt_aux_tap.func = wt_aux_receive;
	WRITE_ONCE(wt_aux_forward_enabled, true);
	dev_add_pack(&wt_aux_tap);
	wt_aux_tap_registered = true;
	mutex_unlock(&wt_aux_route_lock);

	hdd_info("wt aux monitor started on %s freq=%u -> %s",
		 mon->dev->name, freq, parent->dev->name);
	return 0;

fail:
	hdd_warn("wt aux monitor start failed (%d), falling back", ret);
	wlan_hdd_wondertap_aux_stop(hdd_ctx);
	return 0;
}

static void wlan_hdd_wondertap_aux_set_freq(struct hdd_adapter *parent,
					    uint32_t freq)
{
	struct hdd_adapter *mon;
	struct osif_vdev_sync *sync;
	int ret;

	mutex_lock(&wt_aux_route_lock);
	mon = wt_aux_adapter;
	if (!mon || wt_aux_target != parent->dev) {
		mutex_unlock(&wt_aux_route_lock);
		return;
	}
	WRITE_ONCE(wt_aux_forward_enabled, false);
	mutex_unlock(&wt_aux_route_lock);

	ret = osif_vdev_sync_trans_start(mon->dev, &sync);
	if (ret)
		return;

	ret = wlan_hdd_set_mon_chan(mon, freq, CH_WIDTH_20MHZ);
	osif_vdev_sync_trans_stop(sync);
	if (!ret)
		WRITE_ONCE(wt_aux_forward_enabled, true);
}
#else
void wlan_hdd_wondertap_aux_pre_stop(struct hdd_adapter *adapter)
{
}

static inline void wlan_hdd_wondertap_aux_stop(struct hdd_context *hdd_ctx)
{
}

static inline int wlan_hdd_wondertap_aux_start(struct hdd_context *hdd_ctx,
					       struct hdd_adapter *parent,
					       uint32_t freq)
{
	return 0;
}

static inline void wlan_hdd_wondertap_aux_set_freq(struct hdd_adapter *parent,
						   uint32_t freq)
{
}
#endif /* FEATURE_MONITOR_MODE_SUPPORT */

static void wt_publish_event_ctx(struct hdd_wondertap_context *ctx)
{
	unsigned long flags;

	spin_lock_irqsave(&wt_event_lock, flags);
	wt_event_ctx = ctx;
	spin_unlock_irqrestore(&wt_event_lock, flags);
}

static enum phy_ch_width
__wlan_hdd_convert_wt_bandwidth_to_phy_ch_width(qdf_wondertap_rate_bw_t bw)
{
	switch (bw) {
	case WONDERTAP_RATE_BW_20:
		return CH_WIDTH_20MHZ;
	case WONDERTAP_RATE_BW_40:
		return CH_WIDTH_40MHZ;
	case WONDERTAP_RATE_BW_80:
		return CH_WIDTH_80MHZ;
	case WONDERTAP_RATE_BW_160:
		return CH_WIDTH_160MHZ;
#ifdef WLAN_FEATURE_11BE
	case WONDERTAP_RATE_BW_320:
		return CH_WIDTH_320MHZ;
#endif
	default:
		hdd_err("Incorrect bandwidth value:%d", bw);
		return CH_WIDTH_INVALID;
	};
}

static enum hw_mode_bandwidth
wlan_hdd_wondertap_bw_to_hw_mode_bw(qdf_wondertap_rate_bw_t bw)
{
	switch (bw) {
	case WONDERTAP_RATE_BW_20:
		return HW_MODE_20_MHZ;
	case WONDERTAP_RATE_BW_40:
		return HW_MODE_40_MHZ;
	case WONDERTAP_RATE_BW_80:
		return HW_MODE_80_MHZ;
	case WONDERTAP_RATE_BW_160:
		return HW_MODE_160_MHZ;
	case WONDERTAP_RATE_BW_320:
		return HW_MODE_320_MHZ;
	default:
		return HW_MODE_BW_NONE;
	}
}

static QDF_STATUS
__wlan_hdd_set_wondertap_channel(struct hdd_context *hdd_ctx,
				 struct hdd_adapter *adapter,
				 const qdf_wondertap_set_freq_params_t *params)
{
	struct channel_change_req req = {0};
	struct ch_params ch_params = {0};
	enum phy_ch_width ch_width;
	cdp_config_param_type val;
	QDF_STATUS status;
	int ret;

	if (wlan_hdd_change_hw_mode_for_given_chnl(adapter, params->freq,
						   POLICY_MGR_UPDATE_REASON_SET_OPER_CHAN)) {
		hdd_err("Failed to change HW mode");
		return QDF_STATUS_E_FAILURE;
	}

	ch_width =
	     __wlan_hdd_convert_wt_bandwidth_to_phy_ch_width(params->bandwidth);
	if (ch_width == CH_WIDTH_INVALID)
		return QDF_STATUS_E_INVAL;

	ret = hdd_validate_channel_and_bandwidth(adapter, params->freq,
						 ch_width);
	if (ret) {
		hdd_err("Invalid freq:%d and bw:%d combo", params->freq,
			ch_width);
		return QDF_STATUS_E_INVAL;
	}

	req.vdev_id = adapter->vdev_id;
	req.target_chan_freq = params->freq;
	req.ch_width = ch_width;

	ch_params.ch_width = req.ch_width;
	wlan_reg_set_channel_params_for_freq(hdd_ctx->pdev,
					     req.target_chan_freq, 0,
					     &ch_params);

	req.sec_ch_offset = ch_params.sec_ch_offset;
	req.center_freq_seg0 = ch_params.center_freq_seg0;
	req.center_freq_seg1 = ch_params.center_freq_seg1;

	sme_fill_channel_change_request(hdd_ctx->mac_handle, &req,
					eCSR_DOT11_MODE_11ax);

	hdd_debug("dot11mode:%d nw_type:%d", req.dot11mode, req.nw_type);

	status = qdf_event_reset(&g_wt_ctx->wondertap_vdev_event);
	if (QDF_IS_STATUS_ERROR(status)) {
		hdd_err("wondertap vdev up event reset failed:%d", status);
		goto channel_change_req_failed;
	}

	if (ucfg_scan_get_pdev_status(hdd_ctx->pdev) !=
	    SCAN_NOT_IN_PROGRESS)
		wlan_abort_scan(hdd_ctx->pdev,
				wlan_objmgr_pdev_get_pdev_id(hdd_ctx->pdev),
				INVAL_VDEV_ID, INVAL_SCAN_ID, true);

	status = sme_send_channel_change_req(hdd_ctx->mac_handle, &req);
	if (QDF_IS_STATUS_ERROR(status)) {
		hdd_err("channel change request failed");
		goto channel_change_req_failed;
	}

	status = qdf_wait_for_event_completion(&g_wt_ctx->wondertap_vdev_event,
					       WLAN_WONDERTAP_VDEV_OP_TIMEOUT_MS);
	if (QDF_IS_STATUS_ERROR(status)) {
		hdd_err("wondertap vdev up failed:%d", status);
	} else if (!READ_ONCE(g_wt_ctx->vdev_is_up)) {
		status = QDF_STATUS_E_FAILURE;
	} else {
		val.cdp_passthru_vdev_freq = params->freq;
		cdp_txrx_set_vdev_param(cds_get_context(QDF_MODULE_ID_SOC),
					adapter->vdev_id,
					CDP_VDEV_SET_PASSTHRU_FREQ, val);
	}

channel_change_req_failed:
	return status;
}

static WMI_RATE_PREAMBLE
wlan_hdd_convert_wonder_preamble_to_wmi(qdf_wondertap_rate_preamble_t preamble)
{
	switch (preamble) {
	case WONDERTAP_RATE_PREAMBLE_HT:
		return WMI_RATE_PREAMBLE_HT;
	case WONDERTAP_RATE_PREAMBLE_VHT:
		return WMI_RATE_PREAMBLE_VHT;
	case WONDERTAP_RATE_PREAMBLE_HE:
		return WMI_RATE_PREAMBLE_HE;
	case WONDERTAP_RATE_PREAMBLE_EHT:
		return WMI_RATE_PREAMBLE_EHT;
	case WONDERTAP_RATE_PREAMBLE_LEGACY:
	default:
		return WMI_RATE_PREAMBLE_CCK;
	}
}

static int
__wlan_hdd_wondertap_set_fixed_tx_rate(struct hdd_adapter *adapter,
				       const qdf_wondertap_tx_rate_params_t *params)
{
	WMI_RATE_PREAMBLE preamble;
	uint32_t rate_code;
	uint8_t gi;
	int ret;

	preamble = wlan_hdd_convert_wonder_preamble_to_wmi(params->preamble);
	rate_code = hdd_assemble_rate_code(preamble, params->nss - 1,
					   params->mcs);

	ret = wma_cli_set_command(adapter->vdev_id,
				  wmi_vdev_param_fixed_rate,
				  rate_code, VDEV_CMD);
	if (ret)
		hdd_err("Set fixed tx rate for wondertap failed:%d", ret);

	switch (params->gi) {
	case WONDERTAP_RATE_GI_SHORT:
		gi = 1;
		break;
	case WONDERTAP_RATE_GI_1_6_US:
		gi = 2;
		break;
	case WONDERTAP_RATE_GI_3_2_US:
		gi = 3;
		break;
	case WONDERTAP_RATE_GI_DEFAULT:
	case WONDERTAP_RATE_GI_0_8_US:
	default:
		gi = 0;
		break;
	}

	ret = wma_cli_set_command(adapter->vdev_id,
				  wmi_vdev_param_sgi,
				  gi, VDEV_CMD);
	if (ret)
		hdd_err("Set GI for wondertap failed:%d", ret);

	ret = wma_cli_set_command(adapter->vdev_id,
				  wmi_vdev_param_chwidth,
				  params->bw, VDEV_CMD);
	if (ret)
		hdd_err("Set rate bw for wondertap failed:%d", ret);

	return ret;
}

static
void __wlan_hdd_destroy_wondertap_intf(struct hdd_context *hdd_ctx,
				       struct hdd_adapter *adapter)
{
	wt_publish_event_ctx(NULL);
	hdd_close_adapter(hdd_ctx, adapter, true);
}

static struct hdd_adapter *
__wlan_hdd_create_wondertap_intf(struct hdd_context *hdd_ctx,
				 void **handle,
				 const qdf_wondertap_init_params_t *params)
{
	struct hdd_adapter_create_param create_params = {0};
	struct hdd_adapter *adapter;
	uint8_t mac_addr[QDF_MAC_ADDR_SIZE];

	qdf_mem_copy(mac_addr, params->mac_addr, QDF_MAC_ADDR_SIZE);

	adapter = hdd_open_adapter(hdd_ctx, QDF_PASSTHRU_MODE, "wondertap%d",
				   mac_addr, NET_NAME_UNKNOWN, true,
				   &create_params);

	return adapter;
}

static
int __wlan_hdd_stop_wondertap_intf(struct hdd_context *hdd_ctx,
				   struct hdd_adapter *adapter)
{
	QDF_STATUS status;

	wlan_hdd_netif_queue_control(adapter,
				     WLAN_STOP_ALL_NETIF_QUEUE_N_CARRIER,
				     WLAN_CONTROL_PATH);

	ASSERT_RTNL();

	dev_close(adapter->dev);

	wma_passthru_bridge_stop(adapter->vdev_id);

	status = qdf_event_reset(&g_wt_ctx->wondertap_vdev_event);
	if (QDF_IS_STATUS_ERROR(status)) {
		hdd_err("wondertap vdev up event reset failed:%d", status);
		goto done;
	}

	sme_delete_pe_session(hdd_ctx->mac_handle, adapter->vdev_id,
			      QDF_PASSTHRU_MODE);

	status = qdf_wait_for_event_completion(&g_wt_ctx->wondertap_vdev_event,
					       WLAN_WONDERTAP_VDEV_OP_TIMEOUT_MS);
	if (QDF_IS_STATUS_ERROR(status)) {
		hdd_err("wondertap vdev teardown failed:%d", status);
		goto done;
	}

	policy_mgr_decr_session_set_pcl(hdd_ctx->psoc, QDF_PASSTHRU_MODE,
					adapter->vdev_id);

	hdd_stop_adapter(hdd_ctx, adapter);
	hdd_deinit_adapter(hdd_ctx, adapter, true);
	clear_bit(DEVICE_IFACE_OPENED, &adapter->event_flags);

	ucfg_fwol_configure_global_params(hdd_ctx->psoc, hdd_ctx->pdev);
	hdd_set_idle_ps_config(hdd_ctx, true);

	if (!hdd_is_any_interface_open(hdd_ctx))
		hdd_psoc_idle_timer_start(hdd_ctx);

done:
	return qdf_status_to_os_return(status);
}

static
int __wlan_hdd_start_wondertap_intf(struct hdd_context *hdd_ctx,
				    struct hdd_adapter *adapter,
				    const qdf_wondertap_init_params_t *params)
{
	struct wlan_objmgr_vdev *vdev = NULL;
	struct ol_txrx_desc_type txrx_desc = {0};
	struct hdd_adapter *sta_adapter;
	enum phy_ch_width ch_width;
	QDF_STATUS status;
	int ret;

	ret = hdd_start_adapter(adapter);
	if (ret) {
		hdd_err("Failed to start wondertap adapter %d", ret);
		return ret;
	}
	g_wt_ctx->vdev_id = adapter->vdev_id;
	wt_publish_event_ctx(g_wt_ctx);
	set_bit(DEVICE_IFACE_OPENED, &adapter->event_flags);

	if (!policy_mgr_allow_concurrency(hdd_ctx->psoc,
					  PM_PASSTHRU_MODE,
					  params->channel.freq,
					  wlan_hdd_wondertap_bw_to_hw_mode_bw(params->channel.bandwidth),
					  0)) {
		ret = -EPERM;
		goto stop_adapter;
	}

	vdev = hdd_objmgr_get_vdev_by_user(adapter, WLAN_DP_ID);
	if (!vdev) {
		ret = -EINVAL;
		goto stop_adapter;
	}

	status = wlan_vdev_mgr_set_param_bssid(vdev, &params->bssid[0]);
	if (QDF_IS_STATUS_ERROR(status)) {
		ret = qdf_status_to_os_return(status);
		goto stop_adapter;
	}

	status = sme_create_pe_session(hdd_ctx->mac_handle,
				       adapter->mac_addr.bytes,
				       adapter->vdev_id,
				       QDF_PASSTHRU_MODE);
	if (QDF_IS_STATUS_ERROR(status)) {
		hdd_err("pe session create failed:%d", status);
		ret = qdf_status_to_os_return(status);
		goto stop_adapter;
	}

	/* Disable Roaming on all adapters before doing channel change */
	wlan_hdd_disable_roaming(adapter, RSO_PASSTHRU_SET_CHANNEL);

	status = __wlan_hdd_set_wondertap_channel(hdd_ctx, adapter,
						  &params->channel);
	if (QDF_IS_STATUS_ERROR(status)) {
		ret = qdf_status_to_os_return(status);
		goto delete_pe_session;
	}

	ret = __wlan_hdd_wondertap_set_fixed_tx_rate(adapter, &params->tx_rate);
	if (ret)
		goto delete_pe_session;

	sme_set_vdev_sw_retry(adapter->vdev_id,
			      params->data_retry_limit,
			      WMI_VDEV_CUSTOM_SW_RETRY_TYPE_AGGR);

	sme_set_vdev_sw_retry(adapter->vdev_id,
			      params->mgmt_retry_limit,
			      WMI_VDEV_CUSTOM_SW_RETRY_TYPE_NONAGGR);

	policy_mgr_incr_active_session(hdd_ctx->psoc, QDF_PASSTHRU_MODE,
				       adapter->vdev_id);

	status = hdd_passthrough_register_txrx_ops(adapter);
	if (QDF_IS_STATUS_ERROR(status)) {
		hdd_err("wondertap tx/rx ops register failed:%d", status);
		ret = qdf_status_to_os_return(status);
		goto delete_pe_session;
	}

	qdf_mem_copy(txrx_desc.peer_addr.bytes, adapter->mac_addr.bytes,
		     QDF_MAC_ADDR_SIZE);
	txrx_desc.is_qos_enabled = 1;
	ch_width =
		__wlan_hdd_convert_wt_bandwidth_to_phy_ch_width(params->channel.bandwidth);
	txrx_desc.bw = hdd_convert_ch_width_to_cdp_peer_bw(ch_width);

	status = cdp_peer_register(hdd_ctx->psoc->dp_handle, OL_TXRX_PDEV_ID,
				   &txrx_desc);
	if (QDF_IS_STATUS_ERROR(status)) {
		hdd_err("peer registration failed for wondertap:%d", status);
		ret = qdf_status_to_os_return(status);
		goto delete_pe_session;
	}

	if (QDF_IS_STATUS_ERROR(hdd_set_idle_ps_config(hdd_ctx, false)))
		hdd_err("IMPS feature disable failed");

	sta_adapter = hdd_get_adapter(hdd_ctx, QDF_STA_MODE);
	if (sta_adapter)
		wlan_hdd_set_powersave(sta_adapter, false, 0);

	hdd_change_peer_state(adapter, adapter->mac_addr.bytes,
			      OL_TXRX_PEER_STATE_AUTH);

	hdd_bus_bw_compute_timer_start(hdd_ctx);

	hdd_debug("Enabling queues");
	wlan_hdd_netif_queue_control(adapter,
				     WLAN_START_ALL_NETIF_QUEUE_N_CARRIER,
				     WLAN_CONTROL_PATH);

	dev_open(adapter->dev, NULL);

	wma_passthru_bridge_start(vdev, params->channel.freq);

	hdd_objmgr_put_vdev_by_user(vdev, WLAN_DP_ID);

	return 0;

delete_pe_session:
	wma_passthru_bridge_stop(adapter->vdev_id);
	wlan_hdd_enable_roaming(adapter, RSO_PASSTHRU_SET_CHANNEL);

	sme_delete_pe_session(hdd_ctx->mac_handle,
			      adapter->vdev_id,
			      QDF_PASSTHRU_MODE);

stop_adapter:
	if (vdev)
		hdd_objmgr_put_vdev_by_user(vdev, WLAN_DP_ID);
	hdd_stop_no_trans(adapter->dev);

	return ret;
}

static
int wlan_hdd_wondertap_init(void **handle,
			    const qdf_wondertap_init_params_t *params)
{
	struct hdd_context *hdd_ctx = cds_get_context(QDF_MODULE_ID_HDD);
	struct osif_vdev_sync *vdev_sync;
	struct hdd_adapter *adapter;
	struct hdd_wondertap_context *wt_ctx;
	uint8_t curr_cc[REG_ALPHA2_LEN + 1] = {0};
	QDF_STATUS status;
	int errno;

	hdd_enter();

	if (!hdd_ctx || !params || !handle)
		return -EINVAL;

	hdd_info("Self MAC:" QDF_MAC_ADDR_FMT " BSSID:" QDF_MAC_ADDR_FMT " freq:%d bandwidth:%d",
		 QDF_MAC_ADDR_REF(params->mac_addr),
		 QDF_MAC_ADDR_REF(params->bssid), params->channel.freq,
		 params->channel.bandwidth);

	hdd_info("Fixed Tx rate preamble:%d bw:%d gi:%d nss:%d mcs:%d",
		 params->tx_rate.preamble, params->tx_rate.bw,
		 params->tx_rate.gi, params->tx_rate.nss,
		 params->tx_rate.mcs);

	if (params->channel.bandwidth > WONDERTAP_RATE_BW_320 ||
	    params->tx_rate.bw > WONDERTAP_RATE_BW_320 ||
	    params->tx_rate.preamble > WONDERTAP_RATE_PREAMBLE_EHT ||
	    params->tx_rate.gi > WONDERTAP_RATE_GI_3_2_US ||
	    !params->tx_rate.nss)
		return -EINVAL;

	ASSERT_RTNL();

	errno = osif_vdev_sync_create_and_trans(hdd_ctx->parent_dev,
						&vdev_sync);
	if (errno)
		return errno;

	errno = wlan_hdd_validate_context(hdd_ctx);
	if (errno)
		goto destroy_sync;

	if (hdd_get_conparam() != QDF_GLOBAL_MISSION_MODE) {
		hdd_err("Command not allowed in mode:%d", hdd_get_conparam());
		errno = -EPERM;
		goto destroy_sync;
	}

	if (hdd_is_connection_in_progress(NULL, NULL)) {
		errno = -EBUSY;
		goto destroy_sync;
	}

	errno = hdd_trigger_psoc_idle_restart(hdd_ctx);
	if (errno) {
		hdd_err("Idle restart failed %d", errno);
		goto destroy_sync;
	}

	ucfg_reg_get_current_country(hdd_ctx->psoc, curr_cc);

	hdd_info("set regulatory cc:%s curr_cc:%s", params->country_code,
		 curr_cc);

	errno = hdd_reg_set_country(hdd_ctx, (char *)params->country_code);
	if (errno) {
		hdd_info("set country code failed:%d", errno);
		goto destroy_sync;
	}

	wt_ctx = qdf_mem_malloc(sizeof(*wt_ctx));
	if (!wt_ctx) {
		hdd_err("wondertap memory alloc failed");
		errno = -ENOMEM;
		goto mem_malloc_failed;
	}

	status = qdf_event_create(&wt_ctx->wondertap_vdev_event);
	if (QDF_IS_STATUS_ERROR(status)) {
		hdd_err("wondertap vdev up event creation failed");
		errno = qdf_status_to_os_return(status);
		goto create_wondertap_event_failed;
	}

	status = qdf_runtime_lock_init(&wt_ctx->wondertap_rtpm_lock);
	if (QDF_IS_STATUS_ERROR(status)) {
		hdd_err("passthrough mode rtpm lock creation failed");
		errno = qdf_status_to_os_return(status);
		goto create_rtpm_lock_failed;
	}

	status = qdf_wake_lock_create(&wt_ctx->wondertap_wakelock,
				      "wlan_passthrough");
	if (QDF_IS_STATUS_ERROR(status)) {
		hdd_err("passthrough mode wakelock creation failed");
		errno = qdf_status_to_os_return(status);
		goto create_wake_lock_failed;
	}

	qdf_wake_lock_acquire(&wt_ctx->wondertap_wakelock,
			      WIFI_POWER_EVENT_WAKELOCK_PASSTHRU);
	qdf_runtime_pm_prevent_suspend(&wt_ctx->wondertap_rtpm_lock);

	g_wt_ctx = wt_ctx;

	adapter = __wlan_hdd_create_wondertap_intf(hdd_ctx, handle, params);
	if (IS_ERR_OR_NULL(adapter)) {
		errno = qdf_status_to_os_return(QDF_STATUS_E_FAILURE);
		goto create_wondertap_intf_failed;
	}

	wt_ctx->hdd_ctx = hdd_ctx;
	wt_ctx->wt_adapter = adapter;
	osif_vdev_sync_register(adapter->dev, vdev_sync);

	errno = __wlan_hdd_start_wondertap_intf(hdd_ctx, adapter, params);
	if (errno)
		goto start_wondertap_intf_failed;

	wt_ctx->magic = get_random_u32();

	*handle = (void *)wt_ctx->magic;

	osif_vdev_sync_trans_stop(vdev_sync);

	wlan_hdd_wondertap_aux_start(hdd_ctx, adapter, params->channel.freq);

	return errno;

start_wondertap_intf_failed:
	osif_vdev_sync_unregister(adapter->dev);
	__wlan_hdd_destroy_wondertap_intf(hdd_ctx, adapter);

create_wondertap_intf_failed:
	qdf_runtime_pm_allow_suspend(&wt_ctx->wondertap_rtpm_lock);
	qdf_wake_lock_release(&wt_ctx->wondertap_wakelock,
			      WIFI_POWER_EVENT_WAKELOCK_PASSTHRU);
	qdf_wake_lock_destroy(&wt_ctx->wondertap_wakelock);

create_wake_lock_failed:
	qdf_runtime_lock_deinit(&wt_ctx->wondertap_rtpm_lock);

create_rtpm_lock_failed:
	qdf_event_destroy(&wt_ctx->wondertap_vdev_event);

create_wondertap_event_failed:
	qdf_mem_free(wt_ctx);

mem_malloc_failed:
	hdd_reg_set_country(hdd_ctx, curr_cc);

destroy_sync:
	osif_vdev_sync_trans_stop(vdev_sync);
	osif_vdev_sync_destroy(vdev_sync);
	g_wt_ctx = NULL;

	return errno;
}

static
void wlan_hdd_wondertap_deinit(void *handle,
			       const qdf_wondertap_deinit_params_t *params)
{
	struct hdd_context *hdd_ctx;
	struct hdd_adapter *wt_adapter;
	struct hdd_adapter *sta_adapter;
	struct pkt_filter_cfg filter_req = {0};
	struct osif_vdev_sync *vdev_sync;
	int errno;

	hdd_enter();
	if (!g_wt_ctx || handle != (void *)g_wt_ctx->magic) {
		hdd_debug("Incorrect handle received - rejecting deinit");
		return;
	}

	ASSERT_RTNL();

	hdd_ctx = g_wt_ctx->hdd_ctx;
	wt_adapter = g_wt_ctx->wt_adapter;

	wlan_hdd_wondertap_aux_stop(hdd_ctx);

	errno = osif_vdev_sync_trans_start_wait(wt_adapter->dev, &vdev_sync);
	if (errno)
		return;

	errno = wlan_hdd_validate_context(hdd_ctx);
	if (errno)
		goto destroy_sync;

	if (g_wt_ctx->is_frame_filter_set) {
		filter_req.filter_action = HDD_RCV_FILTER_CLEAR;
		errno = wlan_hdd_set_filter(hdd_ctx, &filter_req,
					    wt_adapter->vdev_id);
		if (errno)
			hdd_debug("Clear frame type/subtype based filter failed:%d",
				  errno);
	}

	wlan_hdd_enable_roaming(wt_adapter, RSO_PASSTHRU_SET_CHANNEL);

	errno = __wlan_hdd_stop_wondertap_intf(hdd_ctx, wt_adapter);
	if (errno)
		goto destroy_sync;

	osif_vdev_sync_unregister(wt_adapter->dev);
	osif_vdev_sync_wait_for_ops(vdev_sync);

	__wlan_hdd_destroy_wondertap_intf(hdd_ctx, wt_adapter);

	errno = hdd_reg_set_country(hdd_ctx, (char *)params->country_code);
	if (errno)
		hdd_info("set country code failed:%d", errno);

	sta_adapter = hdd_get_adapter(hdd_ctx, QDF_STA_MODE);
	if (sta_adapter)
		wlan_hdd_set_powersave(sta_adapter, true, 0);

	qdf_runtime_pm_allow_suspend(&g_wt_ctx->wondertap_rtpm_lock);
	qdf_wake_lock_release(&g_wt_ctx->wondertap_wakelock,
			      WIFI_POWER_EVENT_WAKELOCK_PASSTHRU);
	qdf_wake_lock_destroy(&g_wt_ctx->wondertap_wakelock);
	qdf_runtime_lock_deinit(&g_wt_ctx->wondertap_rtpm_lock);
	qdf_event_destroy(&g_wt_ctx->wondertap_vdev_event);

	qdf_mem_free(g_wt_ctx);
	g_wt_ctx = NULL;

destroy_sync:
	osif_vdev_sync_trans_stop(vdev_sync);
	osif_vdev_sync_destroy(vdev_sync);
	hdd_exit();

	return;
}

static
int wlan_hdd_wondertap_set_freq(void *handle,
				const qdf_wondertap_set_freq_params_t *params)
{
	struct hdd_context *hdd_ctx;
	struct hdd_adapter *wt_adapter;
	struct osif_vdev_sync *vdev_sync;
	QDF_STATUS status;
	int errno;

	hdd_info("set_freq:%d bandwidth:%d",
		 params->freq, params->bandwidth);

	if (!g_wt_ctx || handle != (void *)g_wt_ctx->magic) {
		hdd_debug("Incorrect handle received - rejecting set_freq");
		return -EINVAL;
	}

	hdd_ctx = g_wt_ctx->hdd_ctx;
	wt_adapter = g_wt_ctx->wt_adapter;

	errno = osif_vdev_sync_trans_start(wt_adapter->dev, &vdev_sync);
	if (errno)
		return errno;

	errno = wlan_hdd_validate_context(hdd_ctx);
	if (errno)
		goto stop_trans;

	if (!policy_mgr_is_chan_change_allowed_for_passthru(hdd_ctx->psoc,
							    wt_adapter->vdev_id,
							    params->freq,
							    wlan_hdd_wondertap_bw_to_hw_mode_bw(params->bandwidth))) {
		hdd_debug("Channel change not allowed freq:%d bw:%d",
			  params->freq, params->bandwidth);
		errno = -EINVAL;
		goto stop_trans;
	}

	status = __wlan_hdd_set_wondertap_channel(hdd_ctx, wt_adapter, params);
	errno = qdf_status_to_os_return(status);
	if (!errno) {
		struct wlan_objmgr_vdev *vdev;

		vdev = hdd_objmgr_get_vdev_by_user(wt_adapter, WLAN_DP_ID);
		if (vdev) {
			wma_passthru_bridge_set_freq(vdev, params->freq);
			hdd_objmgr_put_vdev_by_user(vdev, WLAN_DP_ID);
		}
	}

stop_trans:
	osif_vdev_sync_trans_stop(vdev_sync);

	if (!errno)
		wlan_hdd_wondertap_aux_set_freq(wt_adapter, params->freq);

	return errno;
}

static
int wlan_hdd_wondertap_set_filter(void *handle,
				  qdf_wondertap_filter_type_t filter_type,
				  const void *params)
{
	struct hdd_context *hdd_ctx;
	struct hdd_adapter *wt_adapter;
	struct osif_vdev_sync *vdev_sync;
	struct pkt_filter_cfg filter_req = {0};
	qdf_wondertap_frame_filter_params_t *filter_params;
	QDF_STATUS status;
	int errno;

	if (!g_wt_ctx || handle != (void *)g_wt_ctx->magic) {
		hdd_debug("Incorrect handle received - rejecting set_filter");
		return -EINVAL;
	}

	if (filter_type != WONDERTAP_FILTER_TYPE_FRAME) {
		hdd_debug("Invalid filter type:%d", filter_type);
		return -EINVAL;
	}

	/* validate the input params */
	filter_params = (qdf_wondertap_frame_filter_params_t *)params;
	if (!filter_params->enabled && !g_wt_ctx->is_frame_filter_set) {
		hdd_debug("No active filter to disable");
		return -EINVAL;
	}

	hdd_ctx = g_wt_ctx->hdd_ctx;
	wt_adapter = g_wt_ctx->wt_adapter;

	errno = osif_vdev_sync_op_start(wt_adapter->dev, &vdev_sync);
	if (errno)
		return errno;

	errno = wlan_hdd_validate_context(hdd_ctx);
	if (errno)
		goto stop_op;

	/* Support only one filter for now so override with latest one */
	if (g_wt_ctx->is_frame_filter_set) {
		filter_req.filter_action = HDD_RCV_FILTER_CLEAR;
		status = wlan_hdd_set_filter(hdd_ctx, &filter_req,
					     wt_adapter->vdev_id);
		hdd_debug("clear frame type/subtype based filter status:%d",
			  status);
		if (!filter_params->enabled || status) {
			errno = qdf_status_to_os_return(status);
			goto stop_op;
		}
	}

	filter_req.filter_action = HDD_RCV_FILTER_SET;
	filter_req.num_params = 1;
	filter_req.params_data[0].protocol_layer = HDD_FILTER_PROTO_TYPE_MAC;
	filter_req.params_data[0].compare_flag = HDD_FILTER_CMP_TYPE_EQUAL;
	filter_req.params_data[0].data_length = 1;
	filter_req.params_data[0].data_offset = 0;
	filter_req.params_data[0].compare_data[0] =
		(filter_params->frame_type | filter_params->frame_subtype);
	filter_req.params_data[0].data_mask[0] = 0xFC;

	status = wlan_hdd_set_filter(hdd_ctx, &filter_req,
				     wt_adapter->vdev_id);
	if (status) {
		hdd_debug("Set frame type/subtype based filter failed:%d",
			  status);
		errno = qdf_status_to_os_return(status);
		goto stop_op;
	}

	g_wt_ctx->is_frame_filter_set = true;
	g_wt_ctx->frame_filter = filter_req.params_data[0].compare_data[0];

stop_op:
	osif_vdev_sync_op_stop(vdev_sync);

	return errno;
}

static int
wlan_hdd_wondertap_set_fixed_tx_rate(void *handle,
				     const qdf_wondertap_tx_rate_params_t *params)
{
	struct hdd_context *hdd_ctx;
	struct hdd_adapter *wt_adapter;
	struct osif_vdev_sync *vdev_sync;
	int errno;

	hdd_info("fixed Tx rate preamble:%d bw:%d gi:%d nss:%d mcs:%d",
		 params->preamble, params->bw, params->gi,
		 params->nss, params->mcs);

	if (!g_wt_ctx || handle != (void *)g_wt_ctx->magic) {
		hdd_debug("Incorrect handle received - rejecting set_fixed_tx_rate");
		return -EINVAL;
	}

	if (params->bw > WONDERTAP_RATE_BW_320 ||
	    params->preamble > WONDERTAP_RATE_PREAMBLE_EHT ||
	    params->gi > WONDERTAP_RATE_GI_3_2_US ||
	    !params->nss)
		return -EINVAL;

	hdd_ctx = g_wt_ctx->hdd_ctx;
	wt_adapter = g_wt_ctx->wt_adapter;

	errno = osif_vdev_sync_trans_start(wt_adapter->dev, &vdev_sync);
	if (errno)
		return errno;

	errno = wlan_hdd_validate_context(hdd_ctx);
	if (errno)
		goto stop_trans;

	errno = __wlan_hdd_wondertap_set_fixed_tx_rate(wt_adapter, params);

stop_trans:
	osif_vdev_sync_trans_stop(vdev_sync);

	return errno;
}

static int
wlan_hdd_wondertap_set_tx_rate_mask(void *handle,
				    const qdf_wondertap_tx_rate_mask_params_t *params)
{
	return -EPERM;
}

static int
wlan_hdd_wondertap_get_capabilities(void *handle,
				    qdf_wondertap_capability_t *features)
{
	struct hdd_context *hdd_ctx = cds_get_context(QDF_MODULE_ID_HDD);
	int ret;

	if (!hdd_ctx)
		return -EBUSY;

	ret = wlan_hdd_validate_context(hdd_ctx);
	if (ret)
		return ret;

	qdf_mem_zero(features, sizeof(*features));

	features->bits.dynamic_freq = 1;
	features->bits.dynamic_fixed_tx_rate = 1;
	features->bits.frame_type_filter = 1;
	features->bits.custom_mgmt_retry_limit = 1;
	features->bits.custom_data_retry_limit = 1;
	if (policy_mgr_is_hw_dbs_capable(hdd_ctx->psoc))
		features->bits.sta_coexist = 1;

	return ret;
}

void hdd_sme_passthrough_mode_callback(uint8_t vdev_id, bool is_up)
{
	unsigned long flags;

	if (cds_is_driver_recovering())
		return;

	spin_lock_irqsave(&wt_event_lock, flags);
	if (wt_event_ctx && wt_event_ctx->vdev_id == vdev_id) {
		wt_event_ctx->vdev_is_up = is_up;
		qdf_event_set(&wt_event_ctx->wondertap_vdev_event);
	}
	spin_unlock_irqrestore(&wt_event_lock, flags);
}

static const qdf_wondertap_ops_t wlan_drv_wondertap_ops = {
	.init = wlan_hdd_wondertap_init,
	.deinit = wlan_hdd_wondertap_deinit,
	.set_freq = wlan_hdd_wondertap_set_freq,
	.set_filter = wlan_hdd_wondertap_set_filter,
	.set_fixed_tx_rate = wlan_hdd_wondertap_set_fixed_tx_rate,
	.set_tx_rate_mask = wlan_hdd_wondertap_set_tx_rate_mask,
	.get_capabilities = wlan_hdd_wondertap_get_capabilities,
};

static const qdf_wondertap_priv_t wlan_drv_wondertap_priv = {
	.ver = WONDER_VERSION_1_4_1,
	.wonder_ops = &wlan_drv_wondertap_ops,
};

int wlan_hdd_wondertap_register_ops(struct device *dev)
{
	return pld_set_vendor_wonder_priv_data(dev, &wlan_drv_wondertap_priv);
}

void wlan_hdd_wondertap_unregister_ops(struct device *dev, bool force_cleanup)
{
	struct hdd_context *hdd_ctx;
	struct hdd_adapter *adapter;
	struct osif_vdev_sync *vdev_sync;
	QDF_STATUS status;

	hdd_enter();
	pld_set_vendor_wonder_priv_data(dev, NULL);
	hdd_debug("g_wt_ctx_valid %d force %d",
		  g_wt_ctx ? 1 : 0, force_cleanup);

	rtnl_lock();

	if (force_cleanup && g_wt_ctx) {
		hdd_ctx = g_wt_ctx->hdd_ctx;
		adapter = g_wt_ctx->wt_adapter;

		wlan_hdd_wondertap_aux_stop(hdd_ctx);

		wlan_hdd_netif_queue_control(adapter,
					     WLAN_STOP_ALL_NETIF_QUEUE_N_CARRIER,
					     WLAN_CONTROL_PATH);

		dev_close(adapter->dev);

		wma_passthru_bridge_stop(adapter->vdev_id);

		qdf_event_reset(&g_wt_ctx->wondertap_vdev_event);
		sme_delete_pe_session(hdd_ctx->mac_handle, adapter->vdev_id,
				      QDF_PASSTHRU_MODE);

		status = qdf_wait_for_event_completion(&g_wt_ctx->wondertap_vdev_event,
						       WLAN_WONDERTAP_VDEV_OP_TIMEOUT_MS);
		if (QDF_IS_STATUS_ERROR(status))
			hdd_err("wondertap vdev teardown failed:%d", status);

		policy_mgr_decr_session_set_pcl(hdd_ctx->psoc, QDF_PASSTHRU_MODE,
						adapter->vdev_id);

		hdd_stop_adapter(hdd_ctx, adapter);
		hdd_deinit_adapter(hdd_ctx, adapter, true);

		vdev_sync = osif_vdev_sync_unregister(adapter->dev);
		osif_vdev_sync_destroy(vdev_sync);

		__wlan_hdd_destroy_wondertap_intf(hdd_ctx, adapter);

		qdf_runtime_pm_allow_suspend(&g_wt_ctx->wondertap_rtpm_lock);
		qdf_wake_lock_release(&g_wt_ctx->wondertap_wakelock,
				      WIFI_POWER_EVENT_WAKELOCK_PASSTHRU);
		qdf_wake_lock_destroy(&g_wt_ctx->wondertap_wakelock);
		qdf_runtime_lock_deinit(&g_wt_ctx->wondertap_rtpm_lock);
		qdf_event_destroy(&g_wt_ctx->wondertap_vdev_event);
		qdf_mem_free(g_wt_ctx);
		g_wt_ctx = NULL;
	}

	rtnl_unlock();
	hdd_exit();
}
