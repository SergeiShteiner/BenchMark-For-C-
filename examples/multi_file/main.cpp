#include "mesh/step.hpp"
#include "physics/step.hpp"
#include <config.hpp>
#include <iostream>

int main()
{
    const int result = mesh::nodeCount() + physics::advance() * scale;
    std::cout << "Example result: " << result << '\n';
    return result == 42 ? 0 : 1;
}
