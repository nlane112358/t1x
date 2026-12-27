#pragma once

#include <memory>
#include <string>
#include <vector>

struct TagValue {
    std::string tag;
    std::string value;
};

using TagValueList = std::vector<std::shared_ptr<TagValue>>;
using TagValueListSPtr = std::shared_ptr<TagValueList>;
