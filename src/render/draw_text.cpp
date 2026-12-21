#include "render/draw.h"

#include "text/unicode.h"

static uint32_t cluster_text_cell_count(Cluster cluster) {
    return cluster.kind == ClusterKind::TabCharacter ? 1 : cluster.cell_count;
}

uint32_t draw_list_add_text(DrawList *list, GlyphAtlas *atlas, float x, float y, String text, FontStyle style, Color color,
                            Color escape_color, uint32_t cell_limit) {
    uint32_t cell = 0;
    uint64_t offset = 0;
    while (offset < text.size) {
        Cluster cluster = cluster_next(text.data + offset, text.size - offset);
        uint32_t cell_count = cluster_text_cell_count(cluster);
        if (cell_count > cell_limit - cell) break;
        float cluster_x = x + (float)cell * atlas->cell_width;
        if (cluster.kind == ClusterKind::Text) {
            draw_list_add_cluster(list, atlas, cluster_x, y, {text.data + offset, cluster.size}, cell_count, style, color);
        } else if (cluster.kind != ClusterKind::TabCharacter) {
            uint8_t digits[6];
            uint32_t digit_count = cluster_write_escape_digits(cluster, digits, sizeof(digits));
            for (uint32_t digit = 0; digit < digit_count; digit += 1) {
                draw_list_add_cluster(list, atlas, cluster_x + (float)digit * atlas->cell_width, y, {digits + digit, 1}, 1,
                                      style, escape_color);
            }
        }
        cell += cell_count;
        offset += cluster.size;
    }
    return cell;
}

uint32_t text_cell_count(String text) {
    uint64_t cell = 0;
    uint64_t offset = 0;
    while (offset < text.size) {
        Cluster cluster = cluster_next(text.data + offset, text.size - offset);
        cell += cluster_text_cell_count(cluster);
        offset += cluster.size;
    }
    return (uint32_t)minimum<uint64_t>(cell, UINT32_MAX);
}
