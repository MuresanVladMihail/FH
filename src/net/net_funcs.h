/* net_funcs.h -- the net_* functions, for the table in c_funcs.c */

#ifndef FH_NET_FUNCS_H_FILE
#define FH_NET_FUNCS_H_FILE

#include "../fh.h"

/* Called by fh_new_program(). */
int fh_net_init_methods(struct fh_program *prog);

#define FN(name) int fn_##name(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args)

FN(net_is_supported);
FN(net_host);
FN(net_client);
FN(net_local_addresses);

FN(net_poll);
FN(net_send);
FN(net_broadcast);
FN(net_flush);
FN(net_disconnect);
FN(net_close);
FN(net_state);
FN(net_id);
FN(net_port);
FN(net_peers);
FN(net_stats);
FN(net_simulate);

FN(net_packet_new);
FN(net_packet_write_bits);
FN(net_packet_write_bool);
FN(net_packet_write_number);
FN(net_packet_write_float);
FN(net_packet_write_string);
FN(net_packet_read_bits);
FN(net_packet_read_bool);
FN(net_packet_read_number);
FN(net_packet_read_float);
FN(net_packet_read_string);
FN(net_packet_is_bad);
FN(net_packet_size);
FN(net_packet_reset);

FN(net_schema_new);

FN(net_history_new);
FN(net_history_write);
FN(net_history_read);
FN(net_history_tick);

#undef FN

#endif /* FH_NET_FUNCS_H_FILE */
