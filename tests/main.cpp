#include "test_framework.hpp"
int main(int argc, char** argv) { return test::run_all(argc > 1 ? argv[1] : ""); }
