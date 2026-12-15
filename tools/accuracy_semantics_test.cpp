// SPDX-License-Identifier: LGPL-2.1-or-later
// Exercise evaluator/driver parity with synthetic pixels and an instrumented
// matcher. No real fingerprint images, templates, or USB device are used.
#include "ftmatch.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>

struct ft_features { int id; bool stored; };
static int forward_calls, reverse_calls;

extern "C" {
int ft_image_quality(const uint16_t *pixels)
{
    return pixels[0] == 42 ? FT_Q_PARTIAL : FT_Q_OK;
}
ft_features *ft_extract(const uint16_t *pixels)
{
    return new ft_features{pixels[0], false};
}
int ft_feature_count(const ft_features *features)
{
    return features && features->id == 43 ? 14 : features ? 20 : 0;
}
void ft_features_free(ft_features *features) { delete features; }
size_t ft_serialize(const ft_features *features, uint8_t **out)
{
    *out = static_cast<uint8_t *>(std::malloc(sizeof(features->id)));
    std::memcpy(*out, &features->id, sizeof(features->id));
    return sizeof(features->id);
}
ft_features *ft_deserialize(const uint8_t *blob, size_t length, size_t *used)
{
    if (length != sizeof(int)) return nullptr;
    int id;
    std::memcpy(&id, blob, sizeof(id));
    if (used) *used = length;
    return new ft_features{id, true};
}
int ft_match_pair(const ft_features *a, const ft_features *b)
{
    const bool forward = a->id <= 40;
    const auto *gallery = forward ? a : b;
    const auto *probe = forward ? b : a;
    if (!gallery->stored || probe->stored)
        throw std::runtime_error("Only gallery descriptors may be quantised");
    if (probe->id == 42 || probe->id == 43)
        throw std::runtime_error("Unusable probe reached the matcher");
    if (forward) ++forward_calls;
    else ++reverse_calls;
    return forward ? 9 : 7;
}
}

#define main accuracy_eval_main
#include "accuracy_eval.cpp"
#undef main

static void images(const std::filesystem::path &root, const char *label,
                   int count, int first_id)
{
    std::filesystem::create_directories(root / label);
    for (int i = 0; i < count; ++i) {
        char name[32];
        std::snprintf(name, sizeof(name), "%02d.pgm", i);
        std::ofstream out(root / label / name, std::ios::binary);
        out << "P5\n64 80\n65535\n";
        const unsigned id = first_id + i;
        for (int pixel = 0; pixel < FT_IMG_W * FT_IMG_H; ++pixel) {
            out.put(static_cast<char>(id >> 8));
            out.put(static_cast<char>(id & 255));
        }
        if (!out) throw std::runtime_error("Cannot write synthetic fixture");
    }
}

int main()
{
    char directory[] = "/tmp/focaltech-eval-test-XXXXXX";
    if (!mkdtemp(directory)) return 1;
    int status = 1;
    try {
        images(directory, "right-index", 60, 1);
        images(directory, "right-middle", 20, 101);
        images(directory, "left-index", 20, 201);
        char program[] = "accuracy_eval";
        char *argv[] = {program, directory, nullptr};
        status = accuracy_eval_main(2, argv);
        // Sixty probes, with one partial and one insufficient-feature probe.
        if (forward_calls != 58 * 40 || reverse_calls != 58 * 40) status = 1;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
    }
    std::filesystem::remove_all(directory);
    return status;
}
