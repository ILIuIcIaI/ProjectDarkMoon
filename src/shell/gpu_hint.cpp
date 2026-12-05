// On PCs with two graphics chips (most gaming laptops), these exports ask the NVIDIA and AMD drivers to run the
// program on the faster one; without them the power-saving chip draws.
extern "C" {
__declspec(dllexport) unsigned long NvOptimusEnablement = 1;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}
