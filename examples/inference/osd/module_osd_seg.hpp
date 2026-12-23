#pragma once

#include "module_osd.hpp"

namespace FFMedia
{

/** Draw YOLOv8 instance masks followed by the regular detection OSD. */
class ModuleOsdSeg : public ModuleOsd
{
public:
    explicit ModuleOsdSeg(const std::string& name);
    ~ModuleOsdSeg() override;

protected:
    void osd(std::shared_ptr<InferBuffer>& output_buffer) override;
};

}  // namespace FFMedia
