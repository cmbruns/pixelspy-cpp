#pragma once
#include "jpeg_load.h"
#include <QImage>
#include <QImageReader>
#include <QString>
#include <cstring>
// JPEG keeps libjpeg-turbo fast path.  Other formats via
// QImageReader plugins (PNG/BMP/GIF/WebP/TIFF...), converted
// to RGB888.  Alpha dropped for now (first slice).
inline DecodedImage load_image_rgb(const char* path) {
    QString p = QString::fromLocal8Bit(path);
    QString lower = p.toLower();
    if (lower.endsWith(".jpg") || lower.endsWith(".jpeg"))
        return load_jpeg_rgb(path);
    QImageReader reader(p);
    reader.setAutoTransform(true);
    QImage img = reader.read();
    DecodedImage out;
    if (img.isNull()) return out;
    img = img.convertToFormat(QImage::Format_RGB888);
    out.width = img.width(); out.height = img.height();
    out.pixels.resize(size_t(out.width) * out.height * 3);
    for (int y = 0; y < out.height; ++y)
        std::memcpy(out.pixels.data() + size_t(y) * out.width * 3,
                    img.constScanLine(y), size_t(out.width) * 3);
    out.ok = true;
    return out;
}
