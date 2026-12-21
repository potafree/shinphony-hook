// screen_e2e_probe: see e2e_probe.h and README.md.
#include <iostream>

#include "e2e_probe.h"

int main(int argc, char** argv) { return shs::probe::Main(argc, argv, std::cin, std::cout, std::cerr); }
