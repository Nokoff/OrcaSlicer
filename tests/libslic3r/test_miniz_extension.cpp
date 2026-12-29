#include <catch2/catch_test_macros.hpp>

#include <boost/filesystem.hpp>
#include <boost/nowide/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include "libslic3r/Exception.hpp"
#include "libslic3r/miniz_extension.hpp"

using namespace Slic3r;

namespace {

struct TemporaryDirectory
{
    boost::filesystem::path path;
    TemporaryDirectory()
    {
        // The application does this at startup, so that paths are UTF-8 on Windows too.
        boost::nowide::nowide_filesystem();
        path = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("orca-zip-%%%%-%%%%");
        boost::filesystem::create_directories(path);
    }
    ~TemporaryDirectory()
    {
        boost::system::error_code ec;
        boost::filesystem::remove_all(path, ec);
    }
    std::string file(const std::string &name) const { return (path / name).string(); }
};

void write_file(const std::string &path, const std::string &content) { boost::nowide::ofstream(path, std::ios::binary) << content; }

std::string read_only_entry(const std::string &zip_path, std::string &entry_name)
{
    mz_zip_archive archive;
    mz_zip_zero_struct(&archive);
    REQUIRE(open_zip_reader(&archive, zip_path));
    REQUIRE(mz_zip_reader_get_num_files(&archive) == 1);
    mz_zip_archive_file_stat stat;
    REQUIRE(mz_zip_reader_file_stat(&archive, 0, &stat));
    entry_name = stat.m_filename;
    std::string content(size_t(stat.m_uncomp_size), '\0');
    REQUIRE(mz_zip_reader_extract_to_mem(&archive, 0, content.data(), content.size(), 0));
    close_zip_reader(&archive);
    return content;
}

} // namespace

TEST_CASE("A single file is zipped and replaces an older archive", "[Zip]")
{
    const TemporaryDirectory dir;
    const std::string        source = dir.file("würfel plate_1.gcode");
    const std::string        zip    = dir.file("würfel.zip");

    for (const std::string &content : {std::string("G1 X1\n"), std::string(200000, 'x') + "end", std::string("M84\n")}) {
        write_file(source, content);
        zip_single_file(source, "plate.gcode", zip);

        std::string entry_name;
        CHECK(read_only_entry(zip, entry_name) == content);
        CHECK(entry_name == "plate.gcode");
        CHECK_FALSE(boost::filesystem::exists(zip + ".tmp"));
    }
}

TEST_CASE("A failed zip keeps the existing archive", "[Zip]")
{
    const TemporaryDirectory dir;
    const std::string        zip = dir.file("out.zip");
    write_file(dir.file("in.gcode"), "G28\n");
    zip_single_file(dir.file("in.gcode"), "in.gcode", zip);

    CHECK_THROWS_AS(zip_single_file(dir.file("missing.gcode"), "in.gcode", zip), FileIOError);
    std::string entry_name;
    CHECK(read_only_entry(zip, entry_name) == "G28\n");
}
