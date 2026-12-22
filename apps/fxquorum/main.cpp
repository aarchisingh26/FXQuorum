#include "fxquorum/config/config.hpp"

#include <cstring>
#include <iostream>
#include <string>

namespace {

void usage(std::ostream& out) {
    out << "usage: fxquorum [--config PATH] [--check-config]\n";
}

}

int main(int argc, char** argv) {
    std::string config_path = "configs/default.json";
    bool check_only = false;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--config" && i + 1 < argc) {
            config_path = argv[++i];
        } else if (arg == "--check-config") {
            check_only = true;
        } else if (arg == "--help" || arg == "-h") {
            usage(std::cout);
            return 0;
        } else {
            usage(std::cerr);
            return 2;
        }
    }

    try {
        auto config = fxq::load_config(config_path);
        std::cout << "config ok: " << fxq::describe(config) << "\n";
        if (check_only) {
            return 0;
        }
    } catch (const fxq::ConfigError& e) {
        std::cerr << "config error: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
