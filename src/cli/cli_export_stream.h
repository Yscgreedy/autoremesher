/*
 * AutoRemesher headless CLI - checked stdio for primary mesh exports.
 */
#ifndef AUTO_REMESHER_CLI_EXPORT_STREAM_H
#define AUTO_REMESHER_CLI_EXPORT_STREAM_H

#include <cerrno>
#include <cstdio>
#include <string>

namespace cli {

enum class ExportFileStage {
    None,
    OpenTemp,
    WriteTemp,
    FlushTemp,
    ReplaceOutput,
};

struct ExportFileError {
    ExportFileStage stage = ExportFileStage::None;
    int errorNumber = 0;
};

class ExportStream {
public:
    explicit ExportStream(const std::string& path)
    {
        errno = 0;
        m_file = std::fopen(path.c_str(), "wb");
        if (nullptr == m_file)
            m_error = { ExportFileStage::OpenTemp, errno };
    }

    ~ExportStream() { close(); }

    ExportStream(const ExportStream&) = delete;
    ExportStream& operator=(const ExportStream&) = delete;

    bool failed() const { return m_error.stage != ExportFileStage::None; }
    ExportFileError error() const { return m_error; }

    template <class... Values>
    void print(const char* format, Values... values)
    {
        if (failed())
            return;
        errno = 0;
        if (std::fprintf(m_file, format, values...) < 0)
            m_error = { ExportFileStage::WriteTemp, errno };
    }

    void put(int character)
    {
        if (failed())
            return;
        errno = 0;
        if (EOF == std::fputc(character, m_file))
            m_error = { ExportFileStage::WriteTemp, errno };
    }

    void write(const void* data, size_t size)
    {
        if (failed())
            return;
        errno = 0;
        if (size != std::fwrite(data, 1, size, m_file))
            m_error = { ExportFileStage::WriteTemp, errno };
    }

    // Closing flushes stdio buffers; it is not a disk durability guarantee.
    void close()
    {
        if (nullptr == m_file)
            return;
        errno = 0;
        const int status = std::fclose(m_file);
        if (0 != status && !failed())
            m_error = { ExportFileStage::FlushTemp, errno };
        m_file = nullptr;
    }

private:
    std::FILE* m_file = nullptr;
    ExportFileError m_error;
};

} // namespace cli

#endif
