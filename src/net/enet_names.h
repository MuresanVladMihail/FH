/* enet_names.h -- ENet's external names, renamed for this copy
 *
 * FH is embedded in other programs, and a game engine is quite likely to link
 * an ENet of its own. Two copies of enet_host_create() in one program do not
 * link, or worse, they do. src/enet/enet.h is not patched, so the names are
 * changed from the outside, before transport.c includes it.
 *
 * The list is what `nm -g` finds in transport.o without this file. It is
 * checked by tests/net/check_symbols.sh.
 */

#ifndef FH_ENET_NAMES_H_FILE
#define FH_ENET_NAMES_H_FILE

#define callbacks                                       fh_enet_callbacks
#define enet_address_get_host_ip_new                    fh_enet_address_get_host_ip_new
#define enet_address_get_host_ip_old                    fh_enet_address_get_host_ip_old
#define enet_address_get_host_new                       fh_enet_address_get_host_new
#define enet_address_get_host_old                       fh_enet_address_get_host_old
#define enet_address_set_host_ip_new                    fh_enet_address_set_host_ip_new
#define enet_address_set_host_ip_old                    fh_enet_address_set_host_ip_old
#define enet_address_set_host_new                       fh_enet_address_set_host_new
#define enet_address_set_host_old                       fh_enet_address_set_host_old
#define enet_crc32                                      fh_enet_crc32
#define enet_deinitialize                               fh_enet_deinitialize
#define enet_free                                       fh_enet_free
#define enet_host_bandwidth_limit                       fh_enet_host_bandwidth_limit
#define enet_host_bandwidth_throttle                    fh_enet_host_bandwidth_throttle
#define enet_host_broadcast                             fh_enet_host_broadcast
#define enet_host_channel_limit                         fh_enet_host_channel_limit
#define enet_host_check_events                          fh_enet_host_check_events
#define enet_host_compress                              fh_enet_host_compress
#define enet_host_connect                               fh_enet_host_connect
#define enet_host_create                                fh_enet_host_create
#define enet_host_destroy                               fh_enet_host_destroy
#define enet_host_flush                                 fh_enet_host_flush
#define enet_host_get_bytes_received                    fh_enet_host_get_bytes_received
#define enet_host_get_bytes_sent                        fh_enet_host_get_bytes_sent
#define enet_host_get_mtu                               fh_enet_host_get_mtu
#define enet_host_get_packets_received                  fh_enet_host_get_packets_received
#define enet_host_get_packets_sent                      fh_enet_host_get_packets_sent
#define enet_host_get_peers_count                       fh_enet_host_get_peers_count
#define enet_host_get_received_data                     fh_enet_host_get_received_data
#define enet_host_random                                fh_enet_host_random
#define enet_host_random_seed                           fh_enet_host_random_seed
#define enet_host_send_raw                              fh_enet_host_send_raw
#define enet_host_send_raw_ex                           fh_enet_host_send_raw_ex
#define enet_host_service                               fh_enet_host_service
#define enet_host_set_intercept                         fh_enet_host_set_intercept
#define enet_in6addr_lookup_host                        fh_enet_in6addr_lookup_host
#define enet_inaddr_map4to6                             fh_enet_inaddr_map4to6
#define enet_inaddr_map6to4                             fh_enet_inaddr_map6to4
#define enet_initialize                                 fh_enet_initialize
#define enet_initialize_with_callbacks                  fh_enet_initialize_with_callbacks
#define enet_linked_version                             fh_enet_linked_version
#define enet_list_clear                                 fh_enet_list_clear
#define enet_list_insert                                fh_enet_list_insert
#define enet_list_move                                  fh_enet_list_move
#define enet_list_remove                                fh_enet_list_remove
#define enet_list_size                                  fh_enet_list_size
#define enet_malloc                                     fh_enet_malloc
#define enet_packet_copy                                fh_enet_packet_copy
#define enet_packet_create                              fh_enet_packet_create
#define enet_packet_create_offset                       fh_enet_packet_create_offset
#define enet_packet_destroy                             fh_enet_packet_destroy
#define enet_packet_get_data                            fh_enet_packet_get_data
#define enet_packet_get_length                          fh_enet_packet_get_length
#define enet_packet_resize                              fh_enet_packet_resize
#define enet_packet_set_free_callback                   fh_enet_packet_set_free_callback
#define enet_peer_disconnect                            fh_enet_peer_disconnect
#define enet_peer_disconnect_later                      fh_enet_peer_disconnect_later
#define enet_peer_disconnect_now                        fh_enet_peer_disconnect_now
#define enet_peer_dispatch_incoming_reliable_commands   fh_enet_peer_dispatch_incoming_reliable_commands
#define enet_peer_dispatch_incoming_unreliable_commands fh_enet_peer_dispatch_incoming_unreliable_commands
#define enet_peer_get_bytes_received                    fh_enet_peer_get_bytes_received
#define enet_peer_get_bytes_sent                        fh_enet_peer_get_bytes_sent
#define enet_peer_get_data                              fh_enet_peer_get_data
#define enet_peer_get_id                                fh_enet_peer_get_id
#define enet_peer_get_ip                                fh_enet_peer_get_ip
#define enet_peer_get_packets_lost                      fh_enet_peer_get_packets_lost
#define enet_peer_get_packets_sent                      fh_enet_peer_get_packets_sent
#define enet_peer_get_port                              fh_enet_peer_get_port
#define enet_peer_get_rtt                               fh_enet_peer_get_rtt
#define enet_peer_get_state                             fh_enet_peer_get_state
#define enet_peer_has_outgoing_commands                 fh_enet_peer_has_outgoing_commands
#define enet_peer_on_connect                            fh_enet_peer_on_connect
#define enet_peer_on_disconnect                         fh_enet_peer_on_disconnect
#define enet_peer_ping                                  fh_enet_peer_ping
#define enet_peer_ping_interval                         fh_enet_peer_ping_interval
#define enet_peer_queue_acknowledgement                 fh_enet_peer_queue_acknowledgement
#define enet_peer_queue_incoming_command                fh_enet_peer_queue_incoming_command
#define enet_peer_queue_outgoing_command                fh_enet_peer_queue_outgoing_command
#define enet_peer_receive                               fh_enet_peer_receive
#define enet_peer_reset                                 fh_enet_peer_reset
#define enet_peer_reset_queues                          fh_enet_peer_reset_queues
#define enet_peer_send                                  fh_enet_peer_send
#define enet_peer_set_data                              fh_enet_peer_set_data
#define enet_peer_setup_outgoing_command                fh_enet_peer_setup_outgoing_command
#define enet_peer_throttle                              fh_enet_peer_throttle
#define enet_peer_throttle_configure                    fh_enet_peer_throttle_configure
#define enet_peer_timeout                               fh_enet_peer_timeout
#define enet_protocol_command_size                      fh_enet_protocol_command_size
#define enet_socket_accept                              fh_enet_socket_accept
#define enet_socket_bind                                fh_enet_socket_bind
#define enet_socket_connect                             fh_enet_socket_connect
#define enet_socket_create                              fh_enet_socket_create
#define enet_socket_destroy                             fh_enet_socket_destroy
#define enet_socket_get_address                         fh_enet_socket_get_address
#define enet_socket_get_option                          fh_enet_socket_get_option
#define enet_socket_listen                              fh_enet_socket_listen
#define enet_socket_receive                             fh_enet_socket_receive
#define enet_socket_send                                fh_enet_socket_send
#define enet_socket_set_option                          fh_enet_socket_set_option
#define enet_socket_shutdown                            fh_enet_socket_shutdown
#define enet_socket_wait                                fh_enet_socket_wait
#define enet_socketset_select                           fh_enet_socketset_select
#define enet_time_get                                   fh_enet_time_get

#endif /* FH_ENET_NAMES_H_FILE */
