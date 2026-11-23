// SPDX-License-Identifier: MIT
// 演示样本：含 STL，可直接 F7 编译运行。
#include <iostream>
#include <vector>
#include <string>

namespace demo {

class Greeter {
public:
    explicit Greeter(std::string name) : name_(std::move(name)) {}

    void greet() const {
        std::cout << "Hello from NotePad-LiteIDE, " << name_ << "!" << std::endl;
        for (int i = 0; i < 3; ++i) {
            std::cout << "  vector[" << i << "] = " << values_[static_cast<std::size_t>(i)] << std::endl;
        }
    }

private:
    std::string name_;
    std::vector<int> values_{1, 2, 3};
};

}  // namespace demo

int main() {
    demo::Greeter greeter("世界");
    greeter.greet();
    return 0;
}
