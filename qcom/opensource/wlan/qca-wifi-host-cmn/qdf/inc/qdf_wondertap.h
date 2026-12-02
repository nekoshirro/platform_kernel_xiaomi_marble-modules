/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: ISC
 */

#ifndef __QDF_WONDERTAP_H__
#define __QDF_WONDERTAP_H__

#ifdef DRIVER_PASSTHRU_MODE
#include <wonder/wondertap.h>

typedef enum wondertap_rate_bw qdf_wondertap_rate_bw_t;
typedef enum wondertap_rate_preamble qdf_wondertap_rate_preamble_t;
typedef enum wondertap_rate_gi qdf_wondertap_rate_gi_t;
typedef enum wondertap_filter_type qdf_wondertap_filter_type_t;

typedef struct wondertap_set_freq_params qdf_wondertap_set_freq_params_t;
typedef struct wondertap_bssid_filter_params qdf_wondertap_bssid_filter_params_t;
typedef struct wondertap_frame_filter_params qdf_wondertap_frame_filter_params_t;
typedef struct wondertap_fixed_tx_rate_params qdf_wondertap_tx_rate_params_t;
typedef struct wondertap_tx_rate_mask_params qdf_wondertap_tx_rate_mask_params_t;
typedef struct wondertap_capability qdf_wondertap_capability_t;
typedef struct wondertap_init_params qdf_wondertap_init_params_t;
typedef struct wondertap_deinit_params qdf_wondertap_deinit_params_t;
typedef struct wondertap_ops qdf_wondertap_ops_t;
typedef struct wondertap_priv qdf_wondertap_priv_t;
typedef struct wonder_txd qdf_wonder_txd_t;
#endif /* DRIVER_PASSTHRU_MODE */

#endif /* __QDF_WONDERTAP_H__ */
