/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "utils/jsonabi.h"

#include <cstdlib>
#include <exception>
#include <iostream>

int main() {
  try {
    return JsonAbi::writeContractsToJson<ContractTypes>();
  } catch (const std::exception& error) {
    std::cerr << "ABI generation failed. " << error.what() << '\n';
    return EXIT_FAILURE;
  }
}

