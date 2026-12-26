/* SPDX-License-Identifier: BSD-2-Clause-Patent */
.syntax unified
.thumb

.global switch_a3_iem_add_build_fn_mft
.thumb_set switch_a3_iem_add_build_fn_mft, 0x001ed6d1

.global switch_a3_wl_init_timer
.thumb_set switch_a3_wl_init_timer, 0x00012b69

.global switch_a3_wl_add_timer
.thumb_set switch_a3_wl_add_timer, 0x00012a19

.global switch_a3_wl_del_timer
.thumb_set switch_a3_wl_del_timer, 0x00012a61

.global switch_a3_frame_get_mgmt
.thumb_set switch_a3_frame_get_mgmt, 0x00025ad5

.global switch_a3_queue_80211_frag
.thumb_set switch_a3_queue_80211_frag, 0x00028a81

.global switch_a3_orig_sendauth
.thumb_set switch_a3_orig_sendauth, 0x00029b71

.global switch_a3_auth_complete
.thumb_set switch_a3_auth_complete, 0x001a5f55

.global switch_a3_orig_rx_eapol
.thumb_set switch_a3_orig_rx_eapol, 0x0018b8ad

.global switch_a3_sec_pktfree
.thumb_set switch_a3_sec_pktfree, 0x0018a839

.global switch_a3_eapol_pktget
.thumb_set switch_a3_eapol_pktget, 0x0007e661

.global switch_a3_sendpkt
.thumb_set switch_a3_sendpkt, 0x0008ae3d

.global switch_a3_wpa_plumb_tk
.thumb_set switch_a3_wpa_plumb_tk, 0x0007e8cd

.global switch_a3_wpa_plumb_gtk
.thumb_set switch_a3_wpa_plumb_gtk, 0x0007e7d1

.global switch_a3_key_delete
.thumb_set switch_a3_key_delete, 0x00055545

.global switch_a3_mfp_igtk_update
.thumb_set switch_a3_mfp_igtk_update, 0x0005cf85

.global switch_a3_bss_mac_event
.thumb_set switch_a3_bss_mac_event, 0x0001ef8d

.global switch_a3_orig_rsn_calc
.thumb_set switch_a3_orig_rsn_calc, 0x0019e393

.global switch_a3_orig_rsn_build
.thumb_set switch_a3_orig_rsn_build, 0x0019e341

.global switch_a3_orig_rsn_parse
.thumb_set switch_a3_orig_rsn_parse, 0x0002eb89
