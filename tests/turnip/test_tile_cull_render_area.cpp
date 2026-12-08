// SPDX-License-Identifier: MIT
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <iterator>
#include <vector>
#include <vulkan/vulkan_core.h>

#define MIN2(a, b) std::min(a, b)

enum chip { A6XX, A7XX, A8XX };
constexpr uint32_t MAX_VIEWPORT_SIZE = 1 << 14;

struct tu_render_pass_state {
   bool has_queries = false;
   bool shared_viewport = false;
   bool has_conditional_rendering = false;
   bool has_suspend_resume = false;
   bool xfb_used = false;
   bool has_tess = false;
};

struct tu_subpass_attachment {
   uint32_t attachment = VK_ATTACHMENT_UNUSED;
};

struct tu_subpass {
   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
   bool custom_resolve = false;
   uint32_t unresolve_count = 0;
   tu_subpass_attachment depth_stencil_attachment;
   uint32_t resolve_count = 0;
   tu_subpass_attachment *resolve_attachments = nullptr;
};

struct tu_render_pass_attachment {
   VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
};

struct tu_render_pass {
   bool has_fdm = false;
   bool has_msrtss = false;
   uint32_t num_views = 0;
   uint32_t subpass_count = 1;
   uint32_t attachment_count = 1;
   tu_render_pass_attachment *attachments = nullptr;
   tu_subpass subpasses[1];
};

struct tu_framebuffer {
   uint32_t width = 121, height = 45, layers = 1;
};

struct tu_tiling_config {
   VkExtent2D tile0 = {32, 16};
};

struct tu_vsc_config {
   VkExtent2D pipe0 = {3, 2};
   VkExtent2D pipe_count;
   VkExtent2D tile_count;
};

struct tu_tile_config {
   struct { uint32_t x, y; } pos;
   uint32_t pipe;
   uint32_t slot_mask;
   VkExtent2D sysmem_extent;
   VkExtent2D gmem_extent;
   bool merged_tile = false;
   uint32_t visible_views = 0;
};

struct tu_cs {
   std::vector<tu_tile_config> rendered;
};

struct tu_cmd_buffer {
   tu_cs cs;
   struct {
      VkCommandBufferLevel level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
   } vk;
   struct {
      const tu_render_pass *pass = nullptr;
      const tu_framebuffer *framebuffer = nullptr;
      const tu_tiling_config *tiling = nullptr;
      tu_render_pass_state rp;
      bool fdm_any_subsampled = false;
      bool fdm_per_layer = false;
      bool per_layer_render_area = false;
      bool predication_active = false;
      uint32_t active_queries = 0;
      VkRect2D render_areas[2] = {{{65, 17}, {3, 3}}};
   } state;
   bool hw_binning = true;
};

/* The tested path is the ordinary tile loop with no FDM offsets. */
static VkOffset2D tu_bin_offset(VkOffset2D, const tu_tiling_config *)
{
   assert(false);
   return {};
}

static bool use_hw_binning(const tu_cmd_buffer *cmd)
{
   return cmd->hw_binning;
}

static bool vk_format_is_depth_or_stencil(VkFormat format)
{
   return format == VK_FORMAT_D32_SFLOAT || format == VK_FORMAT_S8_UINT;
}

static void tu_identity_frag_area(tu_cmd_buffer *, tu_tile_config *)
{
}

template <chip CHIP>
static void tu6_render_tile(tu_cmd_buffer *, tu_cs *cs, const tu_tile_config *tile,
                            const VkOffset2D *, decltype(nullptr), const tu_vsc_config *)
{
   // The real renderer uses this tile's pipe and slot_mask for CP_SET_BIN_DATA5_OFFSET.
   cs->rendered.push_back(*tile);
}

#include "tile_cull.inc"

struct Fixture {
   tu_render_pass_attachment attachment;
   tu_subpass_attachment resolve_slots[2];
   tu_render_pass pass;
   tu_framebuffer fb;
   tu_tiling_config tiling;
   tu_vsc_config vsc{};
   tu_cmd_buffer cmd;

   Fixture()
   {
      pass.attachments = &attachment;
      pass.subpasses[0].resolve_attachments = resolve_slots;
      cmd.state.pass = &pass;
      cmd.state.framebuffer = &fb;
      cmd.state.tiling = &tiling;
   }

   template <chip CHIP = A8XX>
   const std::vector<tu_tile_config> &replay()
   {
      const auto [tile_w, tile_h] = tiling.tile0;
      vsc.tile_count = {(fb.width + tile_w - 1) / tile_w,
                        (fb.height + tile_h - 1) / tile_h};
      const auto [pipe_w, pipe_h] = vsc.pipe0;
      vsc.pipe_count = {(vsc.tile_count.width + pipe_w - 1) / pipe_w,
                        (vsc.tile_count.height + pipe_h - 1) / pipe_h};
      cmd.cs.rendered.clear();
      replay_tiles<CHIP>(&cmd, &vsc);
      return cmd.cs.rendered;
   }

   template <chip CHIP = A8XX>
   uint32_t replay_mask()
   {
      const auto &tiles = replay<CHIP>();
      assert(vsc.tile_count.width * vsc.tile_count.height < 32);
      uint32_t mask = 0;
      for (const auto &tile : tiles)
         mask |= 1u << (tile.pos.y * vsc.tile_count.width + tile.pos.x);
      return mask;
   }
};

constexpr uint32_t all_tiles = (1u << 12) - 1;

static void check_snake_replay()
{
   Fixture f;
   f.cmd.state.render_areas[0] = {{32, 17}, {89, 28}};
   const auto &tiles = f.replay();

   // The skipped first row and partial pipes leave the original bin slots intact.
   const struct { uint32_t x, y, pipe, slot_mask; } expected[] = {
      {2, 1, 0, 1u << 5},
      {1, 1, 0, 1u << 4},
      {3, 1, 1, 1u << 1},
      {3, 2, 3, 1u << 0},
      {1, 2, 2, 1u << 1},
      {2, 2, 2, 1u << 2},
   };
   assert(tiles.size() == std::size(expected));
   for (size_t i = 0; i < std::size(expected); ++i) {
      const auto &tile = tiles[i];
      assert(tile.pos.x == expected[i].x && tile.pos.y == expected[i].y);
      assert(tile.pipe == expected[i].pipe && tile.slot_mask == expected[i].slot_mask);
   }
}

static void check_geometry()
{
   // Each span ends at INT32_MAX. Starting it at 1 instead exceeds UINT32_MAX.
   const struct {
      VkRect2D span, inside, touching, positive_span;
   } cases[] = {
      {{{INT32_MIN, 0}, {UINT32_MAX, 1}},
       {{INT32_MAX - 1, 0}, {1, 1}},
       {{INT32_MAX, 0}, {1, 1}},
       {{1, 0}, {UINT32_MAX, 1}}},
      {{{0, INT32_MIN}, {1, UINT32_MAX}},
       {{0, INT32_MAX - 1}, {1, 1}},
       {{0, INT32_MAX}, {1, 1}},
       {{0, 1}, {1, UINT32_MAX}}},
   };
   for (const auto &test : cases) {
      assert(rects_intersect(test.span, test.inside));
      assert(rects_intersect(test.inside, test.span));
      assert(!rects_intersect(test.span, test.touching));
      assert(!rects_intersect(test.touching, test.span));
      assert(rects_intersect(test.positive_span, test.inside));
      assert(rects_intersect(test.inside, test.positive_span));
   }

   Fixture f;
   auto &area = f.cmd.state.render_areas[0];
   assert(tu_can_cull_render_area_tiles<A8XX>(&f.cmd, false));
   assert(f.replay_mask() == (1u << 6));  // Small centered area skips 11 of 12 tiles.
   area = {{0, 0}, {f.fb.width, f.fb.height}};
   assert(f.replay_mask() == all_tiles);
   area = {{0, 0}, {32, 16}};
   assert(f.replay_mask() == 1);  // Touching the next edges is not overlap.
   area = {{31, 15}, {2, 2}};
   assert(f.replay_mask() == ((1u << 0) | (1u << 1) | (1u << 4) | (1u << 5)));
   area = {{32, 16}, {1, 1}};
   assert(f.replay_mask() == (1u << 5));
   area = {{120, 44}, {1, 1}};
   assert(f.replay_mask() == (1u << 11));  // Partial bottom-right tile.

   // Dynamic rendering sizes the grid from the area's right and bottom edges.
   f.fb = {97, 33, 1};
   area = {{64, 16}, {33, 17}};
   assert(f.replay_mask() == ((1u << 6) | (1u << 7) | (1u << 10) | (1u << 11)));
}

static void check_fallbacks()
{
   {
      Fixture f;
      assert(f.replay_mask<A6XX>() == all_tiles);
      assert(f.replay_mask<A7XX>() == all_tiles);
      assert(!tu_can_cull_render_area_tiles<A8XX>(&f.cmd, true));
      f.cmd.hw_binning = false;
      assert(f.replay_mask() == all_tiles);
   }

   const auto exclusions = {
      +[](Fixture &f) { f.cmd.vk.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY; },
      +[](Fixture &f) { f.pass.has_fdm = true; },
      +[](Fixture &f) { f.cmd.state.fdm_any_subsampled = true; },
      +[](Fixture &f) { f.cmd.state.per_layer_render_area = true; },
      +[](Fixture &f) { f.pass.subpass_count = 2; },
      +[](Fixture &f) { f.fb.layers = 2; },
      +[](Fixture &f) { f.pass.num_views = 1; }, // Single-bit multiview.
      +[](Fixture &f) { f.pass.subpasses[0].samples = VK_SAMPLE_COUNT_4_BIT; },
      +[](Fixture &f) { f.pass.has_msrtss = true; },
      +[](Fixture &f) { f.pass.subpasses[0].depth_stencil_attachment.attachment = 0; },
      +[](Fixture &f) { f.attachment.format = VK_FORMAT_D32_SFLOAT; },
      +[](Fixture &f) { f.attachment.format = VK_FORMAT_S8_UINT; },
      +[](Fixture &f) { f.pass.subpasses[0].custom_resolve = true; },
      +[](Fixture &f) { f.pass.subpasses[0].unresolve_count = 1; },
      +[](Fixture &f) { f.cmd.state.rp.xfb_used = true; },
      +[](Fixture &f) { f.cmd.state.rp.has_tess = true; },
      +[](Fixture &f) { f.cmd.state.render_areas[0].extent.width = 0; },
      +[](Fixture &f) { f.cmd.state.render_areas[0].extent.height = 0; },
      +[](Fixture &f) { f.cmd.state.render_areas[0].offset.x = -1; },
      +[](Fixture &f) { f.cmd.state.render_areas[0].offset.y = -1; },
      +[](Fixture &f) { f.cmd.state.render_areas[0] = {{120, 44}, {2, 1}}; },
      +[](Fixture &f) { f.cmd.state.render_areas[0] = {{120, 44}, {1, 2}}; },
      +[](Fixture &f) { f.cmd.state.render_areas[0] = {{3, 15}, {INT32_MAX, 1}}; },
      +[](Fixture &f) { f.cmd.state.render_areas[0] = {{3, 15}, {1, INT32_MAX}}; },
      +[](Fixture &f) { f.cmd.state.render_areas[0] = {{INT32_MAX, 15}, {UINT32_MAX, 1}}; },
   };
   for (const auto exclude : exclusions) {
      Fixture f;
      exclude(f);
      assert(f.replay_mask() == all_tiles);
   }

   Fixture f;
   f.pass.subpasses[0].resolve_count = 2;
   assert(f.replay_mask() == (1u << 6));  // Dynamic rendering can reserve unused slots.
   f.resolve_slots[1].attachment = 1;
   assert(f.replay_mask() == all_tiles);
}

static void check_recorded_scopes()
{
   {
      Fixture f;
      const auto *pass = f.cmd.state.pass;
      f.cmd.state.pass = nullptr;
      begin_query(&f.cmd);
      begin_query(&f.cmd);
      end_query(&f.cmd);
      f.cmd.state.pass = pass;
      assert(f.replay_mask() == all_tiles);  // One outer query remains active.
      f.cmd.state.pass = nullptr;
      end_query(&f.cmd);
      f.cmd.state.pass = pass;
      assert(f.replay_mask() == (1u << 6));
   }

   {
      Fixture primary, secondary;
      begin_query(&secondary.cmd);
      end_query(&secondary.cmd);
      assert(secondary.cmd.state.active_queries == 0);
      merge_pass(&primary.cmd.state.rp, &secondary.cmd.state.rp);
      assert(primary.replay_mask() == all_tiles);
   }

   {
      Fixture f;
      write_timestamp(&f.cmd);
      assert(f.replay_mask() == all_tiles);
   }

   {
      Fixture primary, secondary;
      begin_conditional(&secondary.cmd);
      secondary.cmd.state.predication_active = false;
      merge_pass(&primary.cmd.state.rp, &secondary.cmd.state.rp);
      assert(primary.replay_mask() == all_tiles);
   }

   {
      Fixture f;
      f.cmd.state.predication_active = true;
      assert(f.replay_mask() == all_tiles);
      begin_renderpass(&f.cmd);
      f.cmd.state.predication_active = false;
      assert(f.replay_mask() == all_tiles);
   }

   for (bool suspending : {false, true}) {
      Fixture part, merged;
      record_rendering_flags(&part.cmd, suspending, !suspending);
      merge_pass(&merged.cmd.state.rp, &part.cmd.state.rp);
      assert(merged.replay_mask() == all_tiles);
   }
}

int main()
{
   check_geometry();
   check_snake_replay();
   check_fallbacks();
   check_recorded_scopes();
   std::puts("Turnip render-area tile culling: PASS");
}
