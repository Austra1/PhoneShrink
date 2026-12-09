#pragma once
#include "image/image.h"
#include <utility>

namespace phoneshrink::queue {
// Minimal test seam over phoneshrink::image::Engine.
class ImageProcessor {
public:
    virtual ~ImageProcessor() = default;
    virtual image::Result compress(const QString &source, const image::Plan &plan,
                                   const QString &workDirectory, const image::Cancel &cancel) const = 0;
};

class LocalImageProcessor final : public ImageProcessor {
public:
    explicit LocalImageProcessor(image::Tools tools = image::Tools::locate()) : engine(std::move(tools)) {}
    image::Result compress(const QString &source, const image::Plan &plan,
                           const QString &workDirectory, const image::Cancel &cancel) const override {
        return engine.compress(source, plan, workDirectory, cancel);
    }
private:
    image::Engine engine;
};
}
