#pragma once
#include <cstdint>
// One address permutation shared by host validation and GPU blits.
#define RSX_TILE_WIDTH 256
#define RSX_TILE_HEIGHT 64
#define RSX_DETILER_CONFIG_FIELDS \
uint32_t prime; \
uint32_t factor; \
uint32_t num_tiles_per_row; \
uint32_t tile_base_address; \
uint32_t tile_size; \
uint32_t tile_address_offset; \
uint32_t tile_rw_offset; \
uint32_t tile_pitch; \
uint32_t tile_bank; \
uint32_t image_width; \
uint32_t image_height; \
uint32_t image_pitch; \
uint32_t image_bpp;
#define RSX_TILED_DMA_ADDRESS_BODY \
const uint32_t row_offset = (row * conf.tile_pitch) + conf.tile_base_address + conf.tile_address_offset; \
const uint32_t this_address = row_offset + (col * conf.image_bpp); \
const uint32_t texel_offset = (this_address - conf.tile_base_address) / RSX_TILE_WIDTH; \
const uint32_t tile_x = texel_offset % conf.num_tiles_per_row; \
const uint32_t tile_y = (texel_offset / conf.num_tiles_per_row) / RSX_TILE_HEIGHT; \
const uint32_t tile_id = tile_y * conf.num_tiles_per_row + tile_x; \
const uint32_t tile_selector = (tile_id + (conf.tile_base_address >> 14)) & 0x3ffff; \
const uint32_t row_address = (tile_selector >> 2) & 0xffff; \
uint32_t bank_selector = 0; \
const uint32_t bank_distribution_lookup[16] = { 0, 1, 2, 3, 2, 3, 0, 1, 1, 2, 3, 0, 3, 0, 1, 2 }; \
if (conf.factor == 1) \
{ \
bank_selector = (tile_selector & 3); \
} \
else if (conf.factor == 2) \
{ \
const uint32_t idx = ((tile_selector + ((tile_y & 1) << 1)) & 3) * 4 + (tile_y & 3); \
bank_selector = bank_distribution_lookup[idx]; \
} \
else if (conf.factor >= 4) \
{ \
const uint32_t idx = (tile_selector & 3) * 4 + (tile_y & 3); \
bank_selector = bank_distribution_lookup[idx]; \
} \
bank_selector = (bank_selector + conf.tile_bank) & 3; \
uint32_t column_selector = 0; \
const uint32_t line_offset_in_tile = (texel_offset / conf.num_tiles_per_row) % RSX_TILE_HEIGHT; \
column_selector |= ((line_offset_in_tile >> 3) & 0x7) << 7; \
column_selector |= ((this_address >> 5) & 0x7) << 4; \
column_selector |= ((line_offset_in_tile >> 0) & 0x3) << 2; \
const uint32_t partition_selector = (((line_offset_in_tile >> 2) & 1) + ((this_address >> 6) & 1)) & 1; \
uint32_t tile_address = 0; \
tile_address |= ((row_address >> 0) & 0xFFFF) << 16; \
tile_address |= ((bank_selector >> 0) & 0x3) << 14; \
tile_address |= ((column_selector >> 4) & 0x3F) << 8; \
tile_address |= ((partition_selector >> 0) & 0x1) << 7; \
tile_address |= ((column_selector >> 2) & 0x3) << 5; \
tile_address |= ((this_address >> 0) & 0x1F) << 0; \
tile_address ^= (((tile_address >> 12) ^ ((bank_selector ^ tile_selector) & 1) ^ (tile_address >> 14)) & 1) << 9; \
tile_address ^= ((tile_address >> 11) & 1) << 10; \
return tile_address;
namespace rsx {
struct detiler_config { RSX_DETILER_CONFIG_FIELDS };
static inline uint32_t tiled_dma_address(uint32_t row,uint32_t col,const detiler_config& conf){ RSX_TILED_DMA_ADDRESS_BODY }
}
