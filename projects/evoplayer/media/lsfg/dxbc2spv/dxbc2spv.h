/* dxbc2spv.h - see dxbc2spv.c */
#ifndef DXBC2SPV_H
#define DXBC2SPV_H
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
/* 0 and *out_spv (free with dxbc2spv_free) on success, < 0 (a vkd3d result) on failure; *out_messages (may be NULL,
 * free with dxbc2spv_free_messages) holds vkd3d's warnings or errors. */
int dxbc2spv(const void *dxbc, size_t size, void **out_spv, size_t *out_size, char **out_messages);
void dxbc2spv_free(void *spv);
void dxbc2spv_free_messages(char *messages);
#ifdef __cplusplus
}
#endif
#endif
