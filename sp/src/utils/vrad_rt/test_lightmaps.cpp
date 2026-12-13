#include "rt_lightmaps.h"
#include <array>

// Exercise the same validator used by RenderNext, including failure atomicity.
int main()
{
    using namespace rtlight;
    Header header;
    header.bytes = 4;
    header.mode = Mode::NoEnvironmentDirect;
    header.bspHash = 123;
    std::array<uint8_t, sizeof(Header) + 4> file{};
    file.back() = 42;
    header.lightingHash = Hash(file.data() + sizeof(Header), 4);
    std::memcpy(file.data(), &header, sizeof(header));
    std::array<uint8_t, 4> out{1, 2, 3, 4};
    auto original = out;
    auto read = [&](Mode mode, uint64_t hash, size_t size)
    { return Load(file.data(), size, mode, hash, out.data(), out.size()); };
    if (read(Mode::Indirect, 123, file.size()) || read(header.mode, 456, file.size())
        || read(header.mode, 123, file.size() - 1))
        return 1;
    for (size_t index = 0; index < file.size(); ++index)
    {
        file[index] ^= 1;
        if (read(header.mode, 123, file.size()))
            return 2;
        file[index] ^= 1;
    }
    if (out != original || !read(header.mode, 123, file.size()))
        return 3;
    if (out != std::array<uint8_t, 4>{0, 0, 0, 42})
        return 4;
    for (Mode mode : {Mode::Full, Mode::Indirect, Mode::NoEnvironmentDirect, Mode::NoSun})
    {
        header.mode = FileMode(mode, true);
        std::memcpy(file.data(), &header, sizeof(header));
        if (read(mode, 123, file.size()) || !read(header.mode, 123, file.size()))
            return 5;
    }
    return 0;
}
