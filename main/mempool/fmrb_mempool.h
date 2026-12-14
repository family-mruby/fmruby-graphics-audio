#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#include "tlsf.h"

#ifdef __cplusplus
extern "C" {
#endif

// Canvas buffer configuration
#define FMRB_CANVAS_BUFFER_BPP    1  // RGB332 format
// Canvases on the whole screen, two buffers each (draw + render). Retro's
// display side (the ESP32 build) holds 8. The Linux build is the simulator of
// either family: its pool holds Modern's 10 (two more for the four extra
// canvases an app may make there, fmruby-core doc/game_tiles_sprites C1), and
// INIT_DISPLAY's flags say which number applies (fmrb_mempool_canvas_set_modern).
#define FMRB_CANVAS_MAX_CANVASES_RETRO   8
#define FMRB_CANVAS_MAX_CANVASES_MODERN 10

// The fullscreen high-resolution screen (SET_SCREEN_MODE). The Linux build
// sizes every canvas buffer to hold a canvas of this size as well as one of
// the base screen; the ESP32 build sizes them to the base screen only.
#define FMRB_CANVAS_HIRES_WIDTH   640
#define FMRB_CANVAS_HIRES_HEIGHT  360

// Generic memory pool structures
typedef struct mempool_block {
    void *ptr;                    // Pointer to memory block
    size_t size;                  // Size of the block
    bool in_use;                  // Allocation status
    struct mempool_block *next;   // Next block in free list
} mempool_block_t;

typedef struct {
    mempool_block_t *blocks;      // Array of blocks
    size_t num_blocks;            // Total number of blocks
    size_t block_size;            // Size of each block
    mempool_block_t *free_list;   // Head of free list
    void *base_ptr;               // Base pointer to allocated memory
} mempool_t;

/**
 * @brief Initialize generic memory pool
 * @param pool Pool structure
 * @param block_size Size of each block
 * @param num_blocks Number of blocks
 * @param use_psram Use PSRAM if available (ESP32 only)
 * @return 0 on success, -1 on failure
 */
int mempool_init(mempool_t *pool, size_t block_size, size_t num_blocks, bool use_psram);

/**
 * @brief Deinitialize memory pool and free all resources
 * @param pool Pool structure
 */
void mempool_deinit(mempool_t *pool);

/**
 * @brief Allocate a block from the pool
 * @param pool Pool structure
 * @return Pointer to allocated block, or NULL if pool is full
 */
void* mempool_alloc(mempool_t *pool);

/**
 * @brief Free a block back to the pool
 * @param pool Pool structure
 * @param ptr Pointer to block to free
 * @return 0 on success, -1 if pointer not found in pool
 */
int mempool_free(mempool_t *pool, void *ptr);

/**
 * @brief Get pool statistics
 * @param pool Pool structure
 * @param used_blocks Output: number of blocks in use
 * @param free_blocks Output: number of free blocks
 */
void mempool_stats(const mempool_t *pool, size_t *used_blocks, size_t *free_blocks);

//---------------------------
// Canvas-specific API
//---------------------------

/**
 * @brief Initialize canvas memory pool
 * Pre-allocates memory for all canvas buffers based on display size
 * Uses ESP32 PSRAM if available, otherwise regular heap
 * @param width Display width in pixels
 * @param height Display height in pixels
 * @param color_depth Color depth in bits (8 for RGB332, reserved for future expansion)
 * @return 0 on success, -1 on failure
 */
int fmrb_mempool_canvas_init(uint16_t width, uint16_t height, uint8_t color_depth);

/**
 * @brief Deinitialize canvas memory pool
 * Frees all pre-allocated memory
 */
void fmrb_mempool_canvas_deinit(void);

/**
 * @brief Allocate a canvas buffer from the pool
 * @return Pointer to buffer (153,600 bytes), or NULL if pool is exhausted
 */
void* fmrb_mempool_canvas_alloc_buffer(void);

/**
 * @brief Free a canvas buffer back to the pool
 * @param buffer Pointer to buffer to free
 * @return 0 on success, -1 if buffer not found in pool
 */
int fmrb_mempool_canvas_free_buffer(void *buffer);

/**
 * @brief Choose the canvas limit of the core's family (from INIT_DISPLAY's
 * flags): FMRB_CANVAS_MAX_CANVASES_MODERN or _RETRO, never past what the pool
 * holds. Retro until told.
 */
void fmrb_mempool_canvas_set_modern(bool modern);

/**
 * @brief Get canvas pool usage statistics
 * @param used_buffers Output: number of buffers in use
 * @param free_buffers Output: number of free buffers
 */
void fmrb_mempool_canvas_get_stats(size_t *used_buffers, size_t *free_buffers);

/**
 * @brief Largest canvas a pool buffer holds, per dimension (Linux build only)
 * The base screen, grown to FMRB_CANVAS_HIRES_WIDTH x _HEIGHT where smaller.
 * 0x0 before fmrb_mempool_canvas_init.
 */
void fmrb_mempool_canvas_max_size(uint16_t *width, uint16_t *height);

//---------------------------
// TLSF-based variable-size pool API
//---------------------------

typedef struct {
    void *base_ptr;       // Allocated pool memory
    size_t pool_size;     // Total pool size in bytes
    tlsf_t tlsf;          // TLSF allocator handle
    pool_t pool;          // TLSF pool reference
} mempool_tlsf_t;

/**
 * @brief Initialize a TLSF-based variable-size memory pool
 * @param pool Pool structure
 * @param pool_size Total size in bytes
 * @param use_psram Use PSRAM if available (ESP32 only)
 * @return 0 on success, -1 on failure
 */
int mempool_tlsf_init(mempool_tlsf_t *pool, size_t pool_size, bool use_psram);

/**
 * @brief Deinitialize TLSF pool and free resources
 */
void mempool_tlsf_deinit(mempool_tlsf_t *pool);

/**
 * @brief Allocate variable-size memory from TLSF pool
 * @param pool Pool structure
 * @param size Requested size in bytes
 * @return Pointer to allocated memory, or NULL on failure
 */
void* mempool_tlsf_alloc(mempool_tlsf_t *pool, size_t size);

/**
 * @brief Free memory back to TLSF pool
 * @param pool Pool structure
 * @param ptr Pointer to free
 */
void mempool_tlsf_free(mempool_tlsf_t *pool, void *ptr);

/**
 * @brief Get TLSF pool statistics
 * @param pool Pool structure
 * @param total_bytes Output: total pool size
 * @param used_bytes Output: bytes allocated
 * @param free_bytes Output: bytes available
 */
void mempool_tlsf_stats(const mempool_tlsf_t *pool,
                         size_t *total_bytes, size_t *used_bytes, size_t *free_bytes);

#ifdef __cplusplus
}
#endif
