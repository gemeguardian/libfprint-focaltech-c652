#include <algorithm>
#include <cmath>
// SPDX-License-Identifier: LGPL-2.1-or-later
// Exact parity of the shared-preparation path, including floating descriptors.
#include "../src/ftmatch.cpp"
#include <opencv2/imgcodecs.hpp>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <stdexcept>

static double old_ms, shared_ms;
static int checked, accepted, rejected;
static void check(const uint16_t *px)
{
    using Clock = std::chrono::steady_clock;
    auto begin = Clock::now();
    int quality = ft_image_quality(px);
    ft_features *old = quality == FT_Q_OK ? ft_extract(px) : nullptr;
    auto middle = Clock::now();
    int combined_quality = -1;
    ft_features *combined = ft_extract_checked(px, &combined_quality);
    auto end = Clock::now();
    old_ms += std::chrono::duration<double, std::milli>(middle - begin).count();
    shared_ms += std::chrono::duration<double, std::milli>(end - middle).count();
    bool equal = quality == combined_quality && bool(old) == bool(combined);
    if (old && combined)
        equal = equal && old->pts == combined->pts && old->desc.size() == combined->desc.size()
                && cv::norm(old->desc, combined->desc, cv::NORM_INF) == 0;
    if (old) ++accepted; else ++rejected;
    ft_features_free(old);
    ft_features_free(combined);
    if (!equal) throw std::runtime_error("quality or feature mismatch");
    ++checked;
}

int main(int argc, char **argv)
{
    try {
        if (argc > 2) throw std::runtime_error("usage: preparation_test [private-dataset]");
        cv::setNumThreads(1);
        // Blank, low-contrast and textured inputs exercise gate and extraction.
        uint16_t px[FT_IMG_W * FT_IMG_H] = {};
        check(px);
        std::fill(std::begin(px), std::end(px), 1000);
        check(px);
        for (int seed = 0; seed < 12; ++seed) {
            cv::RNG rng(seed + 1);
            for (int y = 0; y < FT_IMG_H; ++y)
                for (int x = 0; x < FT_IMG_W; ++x)
                    px[y * FT_IMG_W + x] = 2000 + 300 * std::sin(x * .7 + .01 * y * y)
                        + rng.uniform(-100, 100);
            check(px);
        }
        if (!accepted || !rejected) throw std::runtime_error("missing quality-gate coverage");
        if (argc == 2)
            for (const auto &entry : std::filesystem::recursive_directory_iterator(argv[1])) {
                if (entry.path().extension() != ".pgm") continue;
                cv::Mat image = cv::imread(entry.path().string(), cv::IMREAD_UNCHANGED);
                if (image.type() != CV_16UC1 || image.cols != FT_IMG_W || image.rows != FT_IMG_H)
                    throw std::runtime_error("invalid dataset image");
                check(image.ptr<uint16_t>());
            }
        printf("Exact parity: %d images (%d accepted, %d rejected); separate %.2f ms, shared %.2f ms total\n",
               checked, accepted, rejected, old_ms, shared_ms);
    } catch (const std::exception &error) {
        fprintf(stderr, "%s\n", error.what()); return 1;
    }
}
