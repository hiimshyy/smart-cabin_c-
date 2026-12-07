// Test-only stand-in for libopencv_imgcodecs (its many codec dependencies are not installable
// without root here): writes/reads a binary PPM so the saved FILE can still be inspected pixel
// by pixel. NOT the production codec; the production build links the real imgcodecs.
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>

#include <cstdio>
#include <vector>

namespace cv {

bool imwrite(const String& filename, InputArray img, const std::vector<int>&) {
    Mat m = img.getMat();
    if (m.empty() || m.type() != CV_8UC3) return false;
    FILE* f = std::fopen(filename.c_str(), "wb");
    if (!f) return false;
    std::fprintf(f, "P6\n%d %d\n255\n", m.cols, m.rows);
    for (int y = 0; y < m.rows; ++y) {
        for (int x = 0; x < m.cols; ++x) {
            const Vec3b p = m.at<Vec3b>(y, x);
            const unsigned char rgb[3] = {p[2], p[1], p[0]};
            std::fwrite(rgb, 1, 3, f);
        }
    }
    std::fclose(f);
    return true;
}

bool imencode(const String&, InputArray img, std::vector<uchar>& buf, const std::vector<int>&) {
    Mat m = img.getMat();
    if (m.empty() || m.type() != CV_8UC3) return false;
    char header[64];
    const int n = std::snprintf(header, sizeof(header), "P6\n%d %d\n255\n", m.cols, m.rows);
    buf.assign(header, header + n);
    for (int y = 0; y < m.rows; ++y) {
        for (int x = 0; x < m.cols; ++x) {
            const Vec3b p = m.at<Vec3b>(y, x);
            buf.push_back(p[2]);
            buf.push_back(p[1]);
            buf.push_back(p[0]);
        }
    }
    return true;
}

Mat imread(const String& filename, int) {
    FILE* f = std::fopen(filename.c_str(), "rb");
    if (!f) return Mat();
    int w = 0, h = 0, maxv = 0;
    if (std::fscanf(f, "P6 %d %d %d", &w, &h, &maxv) != 3) {
        std::fclose(f);
        return Mat();
    }
    std::fgetc(f); // the single whitespace after the header
    Mat m(h, w, CV_8UC3);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            unsigned char rgb[3];
            if (std::fread(rgb, 1, 3, f) != 3) {
                std::fclose(f);
                return Mat();
            }
            m.at<Vec3b>(y, x) = Vec3b(rgb[2], rgb[1], rgb[0]);
        }
    }
    std::fclose(f);
    return m;
}

} // namespace cv
