/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <unistd.h>

int main() {
  constexpr char script[] = "./scripts/AIO-setup.sh";
  ::execl(script, script, "--only-deploy", static_cast<char*>(nullptr));
  // The shipped executable script has no interpreter line.
  if (errno == ENOEXEC) {
    ::execl("/bin/sh", "sh", script, "--only-deploy", static_cast<char*>(nullptr));
  }
  std::perror(script);
  return EXIT_FAILURE;
}

