# Utilization Observatory : optional CUDA/NVML hardware-proof backend.
# Isolated: built only when UO_ENABLE_CUDA=ON (default OFF). The core never needs CUDA.
if(NOT CMAKE_CUDA_ARCHITECTURES)
    set(CMAKE_CUDA_ARCHITECTURES "120" CACHE STRING "CUDA architectures of the proof" FORCE)
endif()
enable_language(CUDA)
find_package(CUDAToolkit REQUIRED COMPONENTS nvml)

add_library(uo_cuda_proof_kernels STATIC cuda_proof.cu)
target_link_libraries(uo_cuda_proof_kernels PRIVATE CUDA::cudart)

add_library(uo_cuda_nvml STATIC nvml_util.cpp)
target_include_directories(uo_cuda_nvml PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(uo_cuda_nvml PRIVATE CUDA::nvml)

add_executable(uo_cuda_proof proof_main.cpp)
target_link_libraries(uo_cuda_proof PRIVATE uo_cuda_proof_kernels uo_cuda_nvml utilization_observatory)
target_include_directories(uo_cuda_proof PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
if(UO_BUILD_TESTS)
    add_test(NAME uo_cuda_proof COMMAND uo_cuda_proof)
    set_tests_properties(uo_cuda_proof PROPERTIES SKIP_RETURN_CODE 2 RESOURCE_LOCK gpu)
endif()
