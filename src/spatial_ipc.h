#ifndef SYSTEM4_SPATIAL_IPC_H
#define SYSTEM4_SPATIAL_IPC_H

#include <stddef.h>
#include <stdint.h>

void spatial_ipc_init(void);
void spatial_ipc_publish(char *line);
void spatial_ipc_clear(void);
void spatial_ipc_shutdown(void);

uint64_t spatial_ipc_next_seq(void);
uint64_t spatial_ipc_connect_gen(void);
int spatial_ipc_pid(void);
uint64_t spatial_ipc_hwnd(void);

void spatial_ipc_set_surface_origin(int x, int y);
void spatial_ipc_get_surface_origin(int *x, int *y);

#endif /* SYSTEM4_SPATIAL_IPC_H */
