#include <pixie_cli/application.h>

#include <iostream>

int main(int argc, char** argv) {
  return pixie_cli::Run(argc, argv, std::cin, std::cout, std::cerr);
}
