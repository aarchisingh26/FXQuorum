#pragma once

#include "fxquorum/domain/events.hpp"

#include <string_view>

namespace fxq {

class IngressObserver {
public:
    virtual ~IngressObserver() = default;
    virtual void on_ingress(SourceIndex source, std::string_view kind) = 0;
};

}
