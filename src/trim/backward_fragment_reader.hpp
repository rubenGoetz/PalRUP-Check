
#pragma once

#include <vector>
#include <cassert>
#include <cinttypes>
#include <fstream>

extern "C" {
    #include "../utils/palrup_utils.h"
}

namespace BackwardFragmentReader {

static uint64_t forward_decode_u64(uint8_t*& ptr) {
    uint64_t tmp = 0;
    uint64_t coefficient = 1;

    while (*ptr & 128) {
        tmp += coefficient * (*ptr++ & 127);
        coefficient *= 128;
    }
    tmp += coefficient * *ptr++;

    assert(tmp % 2 == 0);
    return (uint64_t)(tmp / 2);
}

static int forward_decode_int(uint8_t*& ptr) {
    int tmp = 0;
    int coefficient = 1;

    while (*ptr & 128) {
        tmp += coefficient * (*ptr++ & 127);
        coefficient *= 128;
    }
    tmp += coefficient * *ptr++;

    assert(tmp % 2 == 0);
    return (int)(tmp / 2);
}

enum LineType {
    IMPORT = 'i',
    DELETE = 'd',
    ADDITION = 'a'
};

struct PalrupLine {
    LineType type;
};

struct RawPalrupLine : PalrupLine {
    u64 id;
    uint8_t* lits;
    uint8_t* hints;
};

struct ParsedPalrupLine : PalrupLine {
    u64 id;
    std::vector<int> lits;
    std::vector<uint64_t> hints;

    ParsedPalrupLine() = default;
    ParsedPalrupLine(const RawPalrupLine line) : ParsedPalrupLine(line.type, line.id, line.lits, line.hints) {};
    ParsedPalrupLine(LineType type, u64 id, uint8_t* lits, uint8_t* hints) : id(id) {
        this->type = type;
        if (lits) parse_lits(lits);
        if (hints) parse_hints(hints);

        // TODO: sanity checks?
    };

    void parse_lits(uint8_t*& lits) {
        uint8_t *lit_ptr = lits;
        while(true) {
            int lit = forward_decode_int(lit_ptr);
            if (!lit) break;
            this->lits.push_back(lit);
        }
    };

    void parse_hints(uint8_t*& hints) {
        uint8_t *hint_ptr = hints;
        while(true) {
            int hint = forward_decode_u64(hint_ptr);
            if (!hint) break;
            this->hints.push_back(hint);
        }
    };
};


// TODO: add checks for correct file syntax?
// TODO: check unit tests for correctness
class BackwardFragmentReader {
    std::vector<uint8_t> _buffer;
    std::ifstream _fragment;
    RawPalrupLine _current_line;
    bool _eof_reached = false;
    size_t _read_lines = 0;

    int fill_buffer() {
        if (_eof_reached)
            return 0;
        
        // calculate how much data to read
        auto old_size = _buffer.size();
        size_t to_read = _buffer.capacity() - _buffer.size();
        size_t file_size = _fragment.tellg();
        COND_ERR(file_size == -1, "Could not get file size");
        if (file_size <= to_read) {
            _eof_reached = true;
            to_read = file_size;
        }
        if (!to_read)
            return 0;
        _buffer.resize(to_read + old_size);

        // shift _buffer contents
        for (long i = (long)old_size - 1; i >= 0; i--)
            _buffer[to_read + i] = _buffer[i];
        
        // read file to _buffer
        _fragment.seekg(-to_read, std::ios_base::cur);
        if (!_fragment.read(reinterpret_cast<char*>(_buffer.data()), to_read))
            ERROR("Had problems while reading fragment");
        _fragment.seekg(-to_read, std::ios_base::cur);
        return to_read;
    };

    enum FindNullReturnType { FileStart, LitEnd, LineEnd, Error };

    FindNullReturnType find_null(uint8_t* &ptr) {
        uint8_t* start = _buffer.data() + 1;
        assert(_buffer.data() <= ptr);
        assert(ptr <= &_buffer.back());

        while (ptr > start) {
            if (*(--ptr) == 0) {
                assert(ptr >= start);
                assert(*ptr == 0);
                if (*(ptr - 1) == 0)
                    return LineEnd;
                return LitEnd;
            }
        };

        assert(ptr == start);
        int res = fill_buffer();
        ptr += res;
        if (ptr == _buffer.data() + 1) {
            // File is done
            ptr--;
            COND_ERR(!_eof_reached, "File Buffer could not hold whole line");
            COND_ERR(!(*ptr == LineType::ADDITION || *ptr == LineType::IMPORT || *ptr == LineType::DELETE), "File does not begin with valid proof line. First char is %c", *ptr);
            ptr--;
            return FileStart;
        }

        while (ptr > start) {
            if (*(--ptr) == 0) {
                assert(ptr >= start);
                assert(*ptr == 0);
                if (*(ptr - 1) == 0)
                    return LineEnd;
                return LitEnd;
            }
        };

        if (ptr == _buffer.data() + 1) {
            // File is done
            ptr--;
            COND_ERR(!_eof_reached, "File Buffer could not hold whole line");
            COND_ERR(!(*ptr == LineType::ADDITION || *ptr == LineType::IMPORT || *ptr == LineType::DELETE), "File does not begin with valid proof line. First char is %c", *ptr);
            ptr--;
            return FileStart;
        }

        // TODO: adapt buffer size?
        ERROR("File Buffer could not hold whole line");
        return Error;
    }

public:
    BackwardFragmentReader(const std::string path, const int buffer_size = 4 * 1024 * 1024) {
        _buffer.reserve(buffer_size);
        _fragment.rdbuf()->pubsetbuf(0, 0);             // make IO unbuffered
        _fragment.open(path, std::ios::binary | std::ios::ate);
        COND_ERR(!_fragment, "Could not open file at %s", path.c_str());

        // check for empty file
        if (_fragment.tellg() == 0) {
            _eof_reached = true;
            // properly init _current_line, just in case
            _current_line.type = ADDITION;
            _current_line.id = 0;
            _current_line.lits = nullptr;
            _current_line.hints = nullptr;
            return;
        }
        
        // assert that file ended in 00
        _fragment.seekg(-2, std::ios_base::cur);
        char c;
        bool ok = true;
        _fragment.read(&c, 1);
        ok &= !c;
        _fragment.read(&c, 1);
        ok &= !c;
        COND_ERR(!ok, "Fragment has to end in lineending (00).");

        _fragment.seekg(-1, std::ios_base::cur);    // start on first 0 of last line ending
    };
    ~BackwardFragmentReader() = default;

    bool eof() {
        return _eof_reached && !_buffer.size();
    };

    const RawPalrupLine& next() {
        if (_buffer.size() < 2) fill_buffer();

        uint8_t* ptr = _buffer.data() + _buffer.size() - 1;
        uint64_t hint_offset = 0;
        bool hints_found = false;
        
        // find null
        switch (find_null(ptr)) {
            case LitEnd:
                hint_offset = &_buffer.back() - ptr - 1;
                hints_found = true;
                find_null(ptr);
            case LineEnd:
            case FileStart:
                ptr++;
                break;
            default:
                ERROR("No valid lineending found.");
        }

        _read_lines++;
        assert(ptr >= _buffer.data());
        assert(*ptr == LineType::ADDITION || *ptr == LineType::IMPORT || *ptr == LineType::DELETE);
        assert(*ptr == LineType::ADDITION ? hint_offset > 0 : true);
        _current_line.type = static_cast<LineType>(*ptr);
        size_t new_size = std::max(ptr - 1 - _buffer.data(), (long)0);
        switch (_current_line.type) {
            case LineType::DELETE:
                _current_line.id = 0;
                _current_line.lits = nullptr;
                _current_line.hints = ptr + 1;
                COND_ERR(hints_found, " At line -%lu. Deletion line can not have lits.",
                         _read_lines);
                break;
            case LineType::IMPORT:
                _current_line.id = forward_decode_u64(++ptr);
                _current_line.lits = ptr;
                _current_line.hints = nullptr;
                COND_ERR(hints_found, "At line -%lu / ID %lu. Import line can not have hints.",
                         _read_lines, _current_line.id);
                COND_ERR(!_current_line.id, "In line -%lu. Can not have import of ID 0.",
                         _read_lines);
                break;
            case LineType::ADDITION:
                _current_line.id = forward_decode_u64(++ptr);
                _current_line.lits = ptr;
                _current_line.hints = &_buffer.back() - hint_offset;
                COND_ERR(!hints_found | !hint_offset, " At line -%lu / ID %lu. Addition line has to have hints.",
                         _read_lines, _current_line.id);
                COND_ERR(!_current_line.id, "In line -%lu. Can not have addition of ID 0.",
                         _read_lines);
                break;
            default:
                ERROR("Read illegal line type %c", *ptr);
                break;
        }

        _buffer.resize(new_size);
        return _current_line;
    };

};

}   // namespace BackwardFragmentReader