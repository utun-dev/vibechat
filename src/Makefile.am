bin_PROGRAMS = utun
noinst_LIBRARIES = libutun.a

EXTRA_DIST = transport_layer/connection_order.h lwip_tcp/COPYING dnsmasq/COPYING dnsmasq/COPYING-v3 routing_layer/address_profile.h routing_layer/route_ping_doc.md \
    stream/stream_playback_audio.h stream/stream_playback_audio.cpp stream/stream_speech_history.h \
    stream/pcm_catchup.h stream/pcm_catchup.cpp stream/stream_catchup.h stream/stream_live_policy.h config_ini.h config_error.h \
    call/call_audio_history.h call/call_history_store.h call/voice_gap.h call/voice_gap.cpp call/paul_stretch.h chat/chat_network_stats.h

stream_core_files = \
	stream/stream.h \
	stream/stream_stats.h \
	stream/stream.c \
	stream/stream_priv.h \
	stream/stream_optimizer.h \
	stream/stream_optimizer.c \
	stream/stream_wire.h \
	stream/stream_wire.c \
	stream/stream_network.h \
	stream/stream_network.c \
	stream/stream_member.h \
	stream/stream_member.c \
	stream/stream_proto.h \
	stream/stream_media.h stream/stream_latency.h stream/stream_latency.c \
	stream/stream_media.c \
	stream/stream_publisher.h \
	stream/stream_publisher.c \
	stream/stream_viewer.h \
	stream/stream_audio_meter.h \
	stream/stream_audio_meter.c \
	stream/stream_frame_meter.h stream/stream_frame_meter.c \
	stream/stream_video_output_meter.h stream/stream_video_output_meter.c \
	stream/stream_viewer.c \
	stream/stream_media_buffer.h \
	stream/stream_media_buffer.c \
	stream/stream_reserve.h stream/stream_reserve.c \
	stream/stream_playback_clock.h \
	stream/stream_playback_clock.c \
	stream/stream_block.h \
	stream/stream_block.c \
	stream/stream_buffer.h \
	stream/stream_buffer.c \
	stream/stream_metrics.h \
	stream/stream_metrics.c \
	stream/stream_load.h \
	stream/stream_load.c \
	stream/stream_rs_budget.h \
	stream/stream_rs_budget.c \
	stream/stream_source.h \
	stream/stream_source.c

# Sources that are always compiled
group_sources = \
	db_changes.c \
	db_changes.h \
	attachments/store.c \
	attachments/store.h \
	attachments/manifest.c \
	attachments/manifest.h \
	attachments/observe.c \
	attachments/observe.h \
	attachments/service.c \
	attachments/service.h \
	attachments/service_priv.h \
	attachments/group_file.c \
	attachments/group_file.h \
	attachments/download.c \
	attachments/download.h \
	attachments/recovery.c \
	attachments/recovery.h \
	group/admin_log.c \
	group/admin_log.h \
	group/admin_log_proof.c \
	group/admin_log_receive.c \
	group/admin_log_receive.h \
	group/admin_log_store.c \
	group/admin_state.c \
	group/admin_state.h \
	group/admin_replay.c group/admin_replay.h \
	group/member_log.c \
	group/member_log.h \
	group/group_protocol.c \
	group/group_service.c \
	group/group_protocol.h

kanban_sources = \
	kanban/text_merge.c \
	kanban/text_merge.h \
	kanban/kanban_codec.c \
	kanban/kanban_store.c \
	kanban/kanban_sql.c \
	kanban/kanban_sql.h \
	kanban/kanban_cache.c \
	kanban/kanban_read.c \
	kanban/kanban_read.h \
	kanban/kanban_priv.h \
	kanban/kanban.h \
	kanban/kanban_board.c \
	kanban/kanban_core.c \
	kanban/kanban_attachment.c \
	kanban/kanban_attachment.h \
	kanban/kanban_sync.c

utun_CORE_SOURCES = \
	$(group_sources) \
	$(kanban_sources) \
	$(stream_core_files) \
	utun.c \
	utun_instance.c \
	db_schema.c \
	db_schema.h \
	db_storage.c \
	db_storage.h \
	config_parser.c \
	config_error.c \
	config_updater.c \
	routing_layer/route_lib.c \
	routing_layer/route6_lib.c \
	routing_layer/topo_group.c \
	routing_layer/route_ping.c \
	routing_layer/nat_detection.c \
	routing_layer/topo_node.c \
	routing_layer/topo_node_rtt.c \
	routing_layer/topo_node_rtt.h \
	routing_layer/topo_node_load.c \
	routing_layer/topo_node_load.h \
	routing_layer/devgroup.c \
	routing_layer/devgroup.h \
	routing_layer/topo_node_sqlite.c \
	routing_layer/route_connectivity.c \
	routing_layer/sock_match.c \
	routing_layer/conn_mgr_core.c \
	routing_layer/conn_mgr_indirect.c \
	routing_layer/conn_mgr_monitor.c \
	routing_layer/topo_recovery.c \
	routing_layer/topo_group_connect.c \
	chat/db_sync.c \
	routing_layer/routing.c \
	tun_if.c \
	tun_route.c \
	tun_linux.c \
	tun_freebsd.c \
	tun_windows.c \
	transport_layer/etcp.c \
	transport_layer/etcp_tx_stats.c \
	transport_layer/etcp_tx_stats.h \
	transport_layer/etcp_packet_stats.c \
	transport_layer/etcp_packet_stats.h \
	transport_layer/etcp_padding.c \
	transport_layer/etcp_padding.h \
	transport_layer/etcp_session.c \
	transport_layer/etcp_session.h \
	transport_layer/etcp_connections.c \
	transport_layer/stun_nat.c \
	transport_layer/stun_nat.h \
	transport_layer/etcp_keepalive.c \
	transport_layer/etcp_bbr.c \
	transport_layer/etcp_adaptive.c \
	transport_layer/etcp_adaptive.h \
	transport_layer/etcp_adaptive_measure.c \
	transport_layer/etcp_adaptive_policy.c \
	transport_layer/etcp_tx.c \
	transport_layer/etcp_tx.h \
	transport_layer/etcp_rs.c \
	transport_layer/etcp_rs.h \
	transport_layer/etcp_loadbalancer.c \
	transport_layer/etcp_link_io.c \
	transport_layer/etcp_debug.c \
	transport_layer/etcp_dump.c \
	transport_layer/secure_channel.c \
	transport_layer/crypto_pool.c \
	transport_layer/crypto_pool.h \
	transport_layer/transport_lane.c \
	transport_layer/transport_lane.h \
	transport_layer/packet_transport.c \
	transport_layer/packet_transport.h \
	transport_layer/stream_transport.c \
	transport_layer/stream_transport.h \
	transport_layer/reality.c \
	transport_layer/reality_record.c \
	transport_layer/reality_record.h \
	transport_layer/reality_io.c \
	transport_layer/reality_io.h \
	transport_layer/reality_fingerprint.c \
	transport_layer/reality_relay.c \
	transport_layer/crc32.c \
	transport_layer/stcp_link.c \
	transport_layer/stcp.c \
	transport_layer/stcp_server.c \
	transport_layer/stcp_client.c \
	transport_layer/socks_client.c \
	transport_layer/pkt_normalizer.c \
	transport_layer/packet_dump.c \
	transport_layer/etcp_api.c \
	transport_layer/node_conn_direct.c \
	transport_layer/socket_monitor.c \
	transport_layer/auto_socket.c \
	control_server.c \
	firewall.c \
	eim_nat.c \
	nat_transport.c \
	media_delivery/media_delivery.c \
	media_delivery/media_plan.c \
	media_delivery/media_plan.h \
	media_delivery/media_download.c \
	media_delivery/media_index.c \
	media_delivery/file_transfer.c \
	media_delivery/media_trace.h \
	media_delivery/media_probe.h \
	media_delivery/file_transfer.h \
	member_files/protocol.c \
	member_files/protocol.h \
	member_files/disk.c \
	member_files/disk.h \
	member_files/storage.c \
	member_files/storage.h \
	member_files/member_files.c \
	member_files/member_files.h \
	member_files/private.h \
	member_files/transfer.c \
	member_files/worker.c \
	member_files/worker.h \
	media_async/media_async.c \
	media_async/attachment.c \
	media_async/media_crypto.c \
	media_async/media_crypto.h \
	media_async/encrypted_file.c \
	media_async/encrypted_file.h \
	media_async/attachment.h \
	media_async/voice_file.c \
	media_async/voice_file.h \
	media_async/attachment_send.c \
	media_async/attachment_send.h \
	video/video.c \
	transport_layer/dummynet.c \
	ntp_time.c \
	ntp_node_time.c \
	proxy/proxy_protocol.h \
	proxy/tcp_proxy_client.c \
	routing_layer/etcp_router.c \
	routing_layer/multicast.c \
	routing_layer/multicast.h \
	routing_layer/route_tx_stats.c \
	routing_layer/route_tx_stats.h \
	routing_layer/route_crypto.c \
	routing_layer/route_workers.c \
	routing_layer/route_workers.h \
	proxy/tcp_proxy_server.c \
	proxy/udp_proxy.c \
	proxy/socks_proxy.c \
	proxy/http_proxy.c \
	proxy/http_proxy.h \
	proxy/icmp_proxy.c \
	lwip_tcp/lwip_pbuf.c \
	lwip_tcp/lwip_tcp.c \
	lwip_tcp/lwip_tcp_in.c \
	lwip_tcp/lwip_tcp_out.c \
	local_transport/local_transport.c \
	local_transport/local_transport.h \
	local_transport/platform.c \
	local_transport/platform.h \
	local_transport/protocol.h \
	chat/chat_local.c \
	chat/chat_local.h \
	chat/chat_event.c \
	chat/chat_setting.c \
	chat/chat_core.c \
	chat/chat_attachment.c \
	chat/chat_attachment.h \
	chat/chat_member.c \
	chat/chat_member_read.c \
	chat/chat_member_read.h \
	chat/chat_msg.c \
	chat/chat_media.c \
	chat/chat_media.h \
	chat/chat_media_priv.h \
	chat/chat_message.c \
	chat/chat_log.c \
	chat/chat_log_view.c chat/chat_log_index.c \
	chat/chat_log_effects.c \
	chat/chat_recovery.c \
	chat/chat_log_sync.c \
	chat/chat_log.h \
	chat/chat_recovery.h \
	chat/chat_log_priv.h \
	chat/chat_feedback.c \
	chat/chat_feedback.h \
	chat/chat_poll.c \
	chat/chat_poll_codec.c \
	chat/chat_poll.h \
	chat/chat_whisper.c \
	chat/chat_channel.c \
	chat/chat_channel.h \
	chat/chat_profile.c \
	chat/chat_state.c \
	chat/chat_state.h \
	chat/chat_devgroup.c \
	chat/chat_devgroup_async.c \
	chat/chat_devgroup_invite.c \
	chat/chat_devgroup.h \
	chat/chat_clipboard.c \
	chat/chat_clipboard.h \
	chat/chat_mp3.c \
	chat/chat_mp3.h \
	chat/group_avatar.c \
	chat/group_policy.c \
	chat/group_policy_async.c \
	chat/group_info.c \
	chat/group_info.h \
	chat/group_info_async.c \
	chat/group_info_read.c \
	chat/group_info_read.h \
	chat/chat_status.c \
	chat/chat_sync.c \
	chat/chat_sync_sql.c \
	chat/chat_sync_sql.h \
	chat/chat_admin.c \
	chat/chat_admin_sync.c chat/chat_admin_sync.h \
	chat/chat_leave.c chat/chat_leave.h \
	chat/chat_join.c \
	chat/chat_join_port.c \
	chat/chat_join_port.h \
	chat/member_sync.c \
	chat/merkle_sync.c \
	chat/merkle_tree.c \
	chat/merkle_tree.h \
	chat/invite_link.c \
	chat/object_link.c \
	chat/object_link.h \
	chat/invite_build.c \
	chat/invite_lan.c \
	chat/invite_lan.h \
	chat/chat_headless_control.c \
	chat/chat_whisper.h \
	dm/dm_core.c \
	dm/dm_store.c \
	dm/dm_store.h \
	dm/dm_mailbox_store.c \
	dm/dm_mailbox_store.h \
	dm/dm_identity.c \
	dm/dm_identity.h \
	dm/dm_protocol.c \
	dm/dm_protocol.h \
	dm/dm_schema.c \
	dm/dm_schema.h \
	dm/dm_history.c \
	dm/dm_history.h \
	dm/dm_crypto.c \
	dm/dm_mailbox.c \
	dm/dm_media.c \
	dm/dm_media.h \
	dm/dm_media_priv.h \
	dm/dm_media_receipt.c \
	dm/dm_media_receipt.h \
	dm/dm_mailbox_cycle.c \
	dm/dm_mailbox_cycle.h \
	dm/dm_mailbox_media.c \
	dm/dm_mailbox_media.h \
	call/call.c \
	call/call_audio_batch.c \
	call/call_audio_batch.h \
	call/call_video_rate.c \
	call/call_video_rate.h \
	call/call_video.c \
	call/call_video_bitstream.c \
	call/call_video_bitstream.h \
	call/call_video_fixtures.h \
	call/call_video_portrait_fixtures.h \
	call/call_video_fullhd_fixtures.h \
	call/call_video_fast_fixtures.h \
	call/call_video.h \
	call/call_video_transport.c \
	call/call_video_transport.h \
	call/call_video_port.c \
	call/call_video_port.h \
	call/call_video_playout.c \
	call/call_video_playout.h \
	call/call_priv.h \
	call/call_headless.c \
	radio/radio.c \
	radio/radio_call.c \
	radio/radio_call.h \
	radio/radio_headless.c \
	broadcast.c

# libutun: all core sources except main()
libutun_a_SOURCES = \
	$(group_sources) \
	$(kanban_sources) \
	transport_layer/etcp_tx_stats.c \
	transport_layer/etcp_tx_stats.h \
	transport_layer/etcp_packet_stats.c \
	transport_layer/etcp_packet_stats.h \
	$(stream_core_files) \
	utun_instance.c \
	db_schema.c \
	db_schema.h \
	db_storage.c \
	db_storage.h \
	config_parser.c \
	config_error.c \
	config_updater.c \
	routing_layer/route_lib.c \
	routing_layer/route6_lib.c \
	routing_layer/topo_group.c \
	routing_layer/route_ping.c \
	routing_layer/nat_detection.c \
	routing_layer/topo_node.c \
	routing_layer/topo_node_rtt.c \
	routing_layer/topo_node_rtt.h \
	routing_layer/topo_node_load.c \
	routing_layer/topo_node_load.h \
	routing_layer/devgroup.c \
	routing_layer/devgroup.h \
	routing_layer/topo_node_sqlite.c \
	routing_layer/route_connectivity.c \
	routing_layer/sock_match.c \
	routing_layer/conn_mgr_core.c \
	routing_layer/conn_mgr_indirect.c \
	routing_layer/conn_mgr_monitor.c \
	routing_layer/topo_recovery.c \
	routing_layer/topo_group_connect.c \
	chat/db_sync.c \
	routing_layer/routing.c \
	tun_if.c \
	tun_route.c \
	tun_linux.c \
	tun_freebsd.c \
	tun_windows.c \
	transport_layer/etcp.c \
	transport_layer/etcp_padding.c \
	transport_layer/etcp_padding.h \
	transport_layer/etcp_session.c \
	transport_layer/etcp_session.h \
	transport_layer/etcp_connections.c \
	transport_layer/stun_nat.c \
	transport_layer/stun_nat.h \
	transport_layer/etcp_keepalive.c \
	transport_layer/etcp_bbr.c \
	transport_layer/etcp_adaptive.c \
	transport_layer/etcp_adaptive.h \
	transport_layer/etcp_adaptive_measure.c \
	transport_layer/etcp_adaptive_policy.c \
	transport_layer/etcp_tx.c \
	transport_layer/etcp_tx.h \
	transport_layer/etcp_rs.c \
	transport_layer/etcp_rs.h \
	transport_layer/etcp_loadbalancer.c \
	transport_layer/etcp_link_io.c \
	transport_layer/etcp_debug.c \
	transport_layer/etcp_dump.c \
	transport_layer/secure_channel.c \
	transport_layer/crypto_pool.c \
	transport_layer/crypto_pool.h \
	transport_layer/transport_lane.c \
	transport_layer/transport_lane.h \
	transport_layer/packet_transport.c \
	transport_layer/packet_transport.h \
	transport_layer/stream_transport.c \
	transport_layer/stream_transport.h \
	transport_layer/reality.c \
	transport_layer/reality_record.c \
	transport_layer/reality_record.h \
	transport_layer/reality_io.c \
	transport_layer/reality_io.h \
	transport_layer/reality_fingerprint.c \
	transport_layer/reality_relay.c \
	transport_layer/crc32.c \
	transport_layer/stcp_link.c \
	transport_layer/stcp.c \
	transport_layer/stcp_server.c \
	transport_layer/stcp_client.c \
	transport_layer/socks_client.c \
	transport_layer/pkt_normalizer.c \
	transport_layer/packet_dump.c \
	transport_layer/etcp_api.c \
	transport_layer/node_conn_direct.c \
	transport_layer/socket_monitor.c \
	transport_layer/auto_socket.c \
	transport_layer/call_ring.c \
	control_server.c \
	firewall.c \
	eim_nat.c \
	nat_transport.c \
	media_delivery/media_delivery.c \
	media_delivery/media_plan.c \
	media_delivery/media_plan.h \
	media_delivery/media_download.c \
	media_delivery/media_index.c \
	media_delivery/file_transfer.c \
	media_delivery/media_trace.h \
	media_delivery/media_probe.h \
	media_delivery/file_transfer.h \
	member_files/protocol.c \
	member_files/protocol.h \
	member_files/disk.c \
	member_files/disk.h \
	member_files/storage.c \
	member_files/storage.h \
	member_files/member_files.c \
	member_files/member_files.h \
	member_files/private.h \
	member_files/transfer.c \
	member_files/worker.c \
	member_files/worker.h \
	media_async/media_async.c \
	media_async/attachment.c \
	media_async/media_crypto.c \
	media_async/media_crypto.h \
	media_async/encrypted_file.c \
	media_async/encrypted_file.h \
	media_async/attachment.h \
	media_async/voice_file.c \
	media_async/voice_file.h \
	media_async/attachment_send.c \
	media_async/attachment_send.h \
	video/video.c \
	transport_layer/dummynet.c \
	ntp_time.c \
	ntp_node_time.c \
	proxy/proxy_protocol.h \
	proxy/tcp_proxy_client.c \
	routing_layer/etcp_router.c \
	routing_layer/multicast.c \
	routing_layer/multicast.h \
	routing_layer/route_tx_stats.c \
	routing_layer/route_tx_stats.h \
	routing_layer/route_crypto.c \
	routing_layer/route_workers.c \
	routing_layer/route_workers.h \
	proxy/tcp_proxy_server.c \
	proxy/udp_proxy.c \
	proxy/socks_proxy.c \
	proxy/http_proxy.c \
	proxy/http_proxy.h \
	proxy/icmp_proxy.c \
	lwip_tcp/lwip_pbuf.c \
	lwip_tcp/lwip_tcp.c \
	lwip_tcp/lwip_tcp_in.c \
	lwip_tcp/lwip_tcp_out.c \
	local_transport/local_transport.c \
	local_transport/local_transport.h \
	local_transport/platform.c \
	local_transport/platform.h \
	local_transport/protocol.h \
	chat/chat_local.c \
	chat/chat_local.h \
	chat/chat_event.c \
	chat/chat_setting.c \
	chat/chat_core.c \
	chat/chat_attachment.c \
	chat/chat_attachment.h \
	chat/chat_member.c \
	chat/chat_member_read.c \
	chat/chat_member_read.h \
	chat/chat_msg.c \
	chat/chat_media.c \
	chat/chat_media.h \
	chat/chat_media_priv.h \
	chat/chat_message.c \
	chat/chat_log.c \
	chat/chat_log_view.c chat/chat_log_index.c \
	chat/chat_log_effects.c \
	chat/chat_recovery.c \
	chat/chat_log_sync.c \
	chat/chat_log.h \
	chat/chat_recovery.h \
	chat/chat_log_priv.h \
	chat/chat_feedback.c \
	chat/chat_feedback.h \
	chat/chat_poll.c \
	chat/chat_poll_codec.c \
	chat/chat_poll.h \
	chat/chat_channel.c \
	chat/chat_channel.h \
	chat/chat_profile.c \
	chat/chat_state.c \
	chat/chat_state.h \
	chat/chat_devgroup.c \
	chat/chat_devgroup_async.c \
	chat/chat_devgroup_invite.c \
	chat/chat_devgroup.h \
	chat/chat_clipboard.c \
	chat/chat_clipboard.h \
	chat/chat_mp3.c \
	chat/chat_mp3.h \
	chat/group_avatar.c \
	chat/group_policy.c \
	chat/group_policy_async.c \
	chat/group_info.c \
	chat/group_info.h \
	chat/group_info_async.c \
	chat/group_info_read.c \
	chat/group_info_read.h \
	chat/chat_status.c \
	chat/chat_sync.c \
	chat/chat_sync_sql.c \
	chat/chat_sync_sql.h \
	chat/chat_admin.c \
	chat/chat_admin_sync.c chat/chat_admin_sync.h \
	chat/chat_leave.c chat/chat_leave.h \
	chat/chat_join.c \
	chat/chat_join_port.c \
	chat/chat_join_port.h \
	chat/member_sync.c \
	chat/merkle_sync.c \
	chat/invite_link.c \
	chat/object_link.c \
	chat/object_link.h \
	chat/merkle_tree.c \
	chat/merkle_tree.h \
	chat/invite_build.c \
	chat/invite_lan.c \
	chat/invite_lan.h \
	chat/chat_headless_control.c \
	chat/chat_whisper.c \
	chat/chat_whisper.h \
	dm/dm_core.c \
	dm/dm_store.c \
	dm/dm_store.h \
	dm/dm_mailbox_store.c \
	dm/dm_mailbox_store.h \
	dm/dm_identity.c \
	dm/dm_identity.h \
	dm/dm_protocol.c \
	dm/dm_protocol.h \
	dm/dm_schema.c \
	dm/dm_schema.h \
	dm/dm_history.c \
	dm/dm_history.h \
	dm/dm_crypto.c \
	dm/dm_mailbox.c \
	dm/dm_media.c \
	dm/dm_media.h \
	dm/dm_media_priv.h \
	dm/dm_media_receipt.c \
	dm/dm_media_receipt.h \
	dm/dm_mailbox_cycle.c \
	dm/dm_mailbox_cycle.h \
	dm/dm_mailbox_media.c \
	dm/dm_mailbox_media.h \
	call/call.c \
	call/call_audio_batch.c \
	call/call_audio_batch.h \
	call/call_video_rate.c \
	call/call_video_rate.h \
	call/call_video.c \
	call/call_video_bitstream.c \
	call/call_video.h \
	call/call_video_transport.c \
	call/call_video_transport.h \
	call/call_video_port.c \
	call/call_video_port.h \
	call/call_video_playout.c \
	call/call_video_playout.h \
	call/call_priv.h \
	call/call_headless.c \
	radio/radio.c \
	radio/radio_call.c \
	radio/radio_call.h \
	radio/radio_headless.c \
	broadcast.c
libutun_a_CFLAGS = $(utun_CFLAGS)

# Platform-specific TUN libs (Windows only)
utun_TUN_LIBS = @TUN_LIBS@

utun_SOURCES = utun.c

# Include paths
utun_CFLAGS = \
	-I$(top_srcdir)/lib \
	-I$(top_srcdir)/src \
	-I$(top_srcdir)/src/transport_layer \
	-I$(top_srcdir)/src/routing_layer \
	-I$(top_srcdir)/src/media_delivery \
	-I$(top_srcdir)/src/media_async \
	-I$(top_srcdir)/src/video \
	-I$(top_srcdir)/src/call \
	-I$(top_srcdir)/src/uip \
	-g \
	-DUSE_SQLITE \
	-DSQLITE_THREADSAFE=1 \
	$(DEBUG_FLAGS)

# Libraries
utun_LDADD = \
	libutun.a \
	$(top_builddir)/lib/libuasync.a \
	$(UASYNC_RT_LIBS) \
	$(top_builddir)/lib/libopus/libopus_internal.a \
	-lpthread \
	-lm \
	-lcrypto \
	$(utun_TUN_LIBS)

if HAVE_WHISPER
utun_CFLAGS += -DHAVE_WHISPER
utun_LDADD += @WHISPER_LIBS@
endif

if HAVE_FFMPEG
utun_CFLAGS += -DHAVE_FFMPEG @FFMPEG_CFLAGS@
utun_LDADD += @FFMPEG_LIBS@
endif

if HAVE_SILERO_VAD
utun_CFLAGS += -DHAVE_SILERO_VAD
utun_LDADD += @SILERO_VAD_LIBS@
endif

# Copy binary to project root after building
all-local: copy-to-root

copy-to-root: utun$(EXEEXT)
	@cp -f utun$(EXEEXT) $(top_srcdir)/
if OS_WINDOWS
	@cp -f $(top_srcdir)/lib/wintun.dll $(top_srcdir)/ 2>/dev/null || echo "Warning: wintun.dll not found in lib/"
	@cp -f $(srcdir)/utun.manifest $(top_srcdir)/utun.exe.manifest 2>/dev/null || true
endif

# Clean
clean-local:
	@true

# Install directories
install-exec-hook:
	$(MKDIR_P) $(DESTDIR)$(bindir)
	$(MKDIR_P) $(DESTDIR)$(sysconfdir)/utun
