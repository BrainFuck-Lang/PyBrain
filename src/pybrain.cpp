#include <python3.13/Python.h>

#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <print>

namespace fs = std::filesystem;

namespace {

struct PyDeleter {
    void operator()(PyObject* object) const noexcept {
        Py_XDECREF(object);
    }
};

using PyRef = std::unique_ptr<PyObject, PyDeleter>;
using Memory = std::vector<std::int64_t>;
using Plugin = std::shared_ptr<PyObject>;

[[noreturn]] void throw_python_error(const std::string& context) {
    PyErr_Print();
    throw std::runtime_error(context);
}

PyRef checked(PyObject* object, const std::string& context) {
    if (object == nullptr) {
        throw_python_error(context);
    }
    return PyRef(object);
}

int decode_utf8(std::string_view text, std::size_t offset, std::size_t& width) {
    const auto first = static_cast<unsigned char>(text[offset]);
    if (first < 0x80) {
        width = 1;
        return first;
    }

    int value = 0;
    if ((first & 0xE0) == 0xC0) {
        width = 2;
        value = first & 0x1F;
    } else if ((first & 0xF0) == 0xE0) {
        width = 3;
        value = first & 0x0F;
    } else if ((first & 0xF8) == 0xF0) {
        width = 4;
        value = first & 0x07;
    } else {
        throw std::runtime_error("Input is not valid UTF-8");
    }

    if (offset + width > text.size()) {
        throw std::runtime_error("Input ends inside a UTF-8 character");
    }
    for (std::size_t index = 1; index < width; ++index) {
        const auto next = static_cast<unsigned char>(text[offset + index]);
        if ((next & 0xC0) != 0x80) {
            throw std::runtime_error("Input is not valid UTF-8");
        }
        value = (value << 6) | (next & 0x3F);
    }
    return value;
}

std::string encode_utf8(std::int64_t value) {
    if (value < 0 || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF)) {
        throw std::runtime_error("Cell value is not a valid Unicode code point");
    }
    std::string output;
    if (value <= 0x7F) {
        output.push_back(static_cast<char>(value));
    } else if (value <= 0x7FF) {
        output.push_back(static_cast<char>(0xC0 | (value >> 6)));
        output.push_back(static_cast<char>(0x80 | (value & 0x3F)));
    } else if (value <= 0xFFFF) {
        output.push_back(static_cast<char>(0xE0 | (value >> 12)));
        output.push_back(static_cast<char>(0x80 | ((value >> 6) & 0x3F)));
        output.push_back(static_cast<char>(0x80 | (value & 0x3F)));
    } else {
        output.push_back(static_cast<char>(0xF0 | (value >> 18)));
        output.push_back(static_cast<char>(0x80 | ((value >> 12) & 0x3F)));
        output.push_back(static_cast<char>(0x80 | ((value >> 6) & 0x3F)));
        output.push_back(static_cast<char>(0x80 | (value & 0x3F)));
    }
    return output;
}

PyRef make_python_list(const Memory& values) {
    PyRef list = checked(PyList_New(static_cast<Py_ssize_t>(values.size())),
                         "Could not create Python list");
    for (std::size_t index = 0; index < values.size(); ++index) {
        PyObject* value = PyLong_FromLongLong(values[index]);
        if (value == nullptr) {
            throw_python_error("Could not convert a memory cell to Python");
        }
        PyList_SET_ITEM(list.get(), static_cast<Py_ssize_t>(index), value);
    }
    return list;
}

Memory read_python_list(PyObject* list) {
    if (!PyList_Check(list)) {
        throw std::runtime_error("Python plugin replaced the memory list with a non-list");
    }

    const Py_ssize_t size = PyList_Size(list);
    Memory result(static_cast<std::size_t>(size));
    for (Py_ssize_t index = 0; index < size; ++index) {
        PyObject* value = PyList_GetItem(list, index);
        const long long converted = PyLong_AsLongLong(value);
        if (converted == -1 && PyErr_Occurred()) {
            throw_python_error("Python plugin put a non-integer or out-of-range value in memory");
        }
        result[static_cast<std::size_t>(index)] = converted;
    }
    return result;
}

class PluginRegistry {
public:
    void load(const fs::path& folder) {
        std::error_code error;
        fs::directory_iterator iterator(folder, error);
        if (error) {
            throw std::runtime_error("Could not list plugin folder '" + folder.string() +
                                     "': " + error.message());
        }

        if (!Py_IsInitialized()) {
            Py_Initialize();
        }

        for (const auto& entry : iterator) {
            if (!entry.is_regular_file() || entry.path().extension() != ".py") {
                continue;
            }
            load_module(entry.path());
        }
    }

    void call(const std::string& name, Memory& memory,
              const std::vector<std::int64_t>& arguments) const {
        const auto found = functions_.find(name);
        if (found == functions_.end()) {
            throw std::runtime_error("External function '" + name + "' not found");
        }

        PyRef python_memory = make_python_list(memory);
        PyRef python_arguments = make_python_list(arguments);
        PyRef result = checked(
            PyObject_CallFunctionObjArgs(found->second.get(), python_memory.get(),
                                         python_arguments.get(), nullptr),
            "Python plugin function '" + name + "' failed");
        (void)result;
        memory = read_python_list(python_memory.get());
    }

private:
    std::unordered_map<std::string, Plugin> functions_;

    void load_module(const fs::path& path) {
        const std::string module_name = path.stem().string();
        PyRef importlib = checked(PyImport_ImportModule("importlib.util"),
                                  "Could not import importlib.util");
        PyRef spec_factory = checked(PyObject_GetAttrString(importlib.get(),
                                                           "spec_from_file_location"),
                                     "Could not access spec_from_file_location");
        PyRef name = checked(PyUnicode_FromString(module_name.c_str()),
                             "Could not create plugin module name");
        const std::string path_string = fs::absolute(path).string();
        PyRef filename = checked(PyUnicode_FromString(path_string.c_str()),
                                 "Could not create plugin path");
        PyRef spec = checked(PyObject_CallFunctionObjArgs(spec_factory.get(), name.get(),
                                                          filename.get(), nullptr),
                             "Could not create plugin spec for '" + path_string + "'");
        PyRef module_factory = checked(PyObject_GetAttrString(importlib.get(),
                                                              "module_from_spec"),
                                       "Could not access module_from_spec");
        PyRef module = checked(PyObject_CallFunctionObjArgs(module_factory.get(), spec.get(),
                                                            nullptr),
                               "Could not create plugin module '" + module_name + "'");

        PyObject* modules = PyImport_GetModuleDict();
        if (modules == nullptr || PyDict_SetItem(modules, name.get(), module.get()) != 0) {
            throw_python_error("Could not register plugin module '" + module_name + "'");
        }

        PyRef loader = checked(PyObject_GetAttrString(spec.get(), "loader"),
                               "Plugin spec has no loader");
        PyRef execute = checked(PyObject_GetAttrString(loader.get(), "exec_module"),
                                "Plugin loader has no exec_module");
        PyRef executed = checked(PyObject_CallFunctionObjArgs(execute.get(), module.get(),
                                                              nullptr),
                                 "Could not execute plugin '" + path_string + "'");
        (void)executed;

        PyRef names = checked(PyObject_Dir(module.get()), "Could not inspect plugin module");
        const Py_ssize_t count = PyList_Size(names.get());
        for (Py_ssize_t index = 0; index < count; ++index) {
            PyObject* python_name = PyList_GetItem(names.get(), index);
            const char* utf8_name = PyUnicode_AsUTF8(python_name);
            if (utf8_name == nullptr) {
                throw_python_error("Could not read a plugin function name");
            }
            PyRef value = checked(PyObject_GetAttr(module.get(), python_name),
                                  "Could not read plugin attribute");
            if (PyCallable_Check(value.get())) {
                PyObject* retained = value.release();
                functions_[utf8_name] = Plugin(retained, [](PyObject* object) {
                    Py_DECREF(object);
                });
            }
        }
    }
};

class SourceLoader {
public:
    std::string load(const fs::path& path) {
        const fs::path absolute = fs::absolute(path).lexically_normal();
        const std::string key = absolute.string();
        if (!loaded_.insert(key).second) {
            return {};
        }

        std::ifstream input(path);
        if (!input) {
            throw std::runtime_error("Could not open Brainfuck source '" + path.string() + "'");
        }

        std::string result;
        std::string line;
        while (std::getline(input, line)) {
            const auto first = line.find_first_not_of(" \t\n\r\f\v");
            if (first == std::string::npos) {
                line.clear();
            } else {
                const auto last = line.find_last_not_of(" \t\n\r\f\v");
                line = line.substr(first, last - first + 1);
            }

            if (line.starts_with("#import")) {
                const auto start = line.find('"');
                const auto end = line.rfind('"');
                if (start == std::string::npos || end == start) {
                    throw std::runtime_error("Malformed #import directive in '" +
                                             absolute.string() + "'");
                }
                const fs::path imported = absolute.parent_path() /
                                          line.substr(start + 1, end - start - 1);
                result += load(imported);
            } else {
                result += line;
            }
            result.push_back('\n');
        }
        if (!result.empty()) {
            result.pop_back();
        }
        return result;
    }

private:
    std::unordered_set<std::string> loaded_;
};

struct Function {
    std::size_t start;
    std::size_t end;
};

struct CallFrame {
    std::size_t return_address;
    std::size_t end;
};

class Interpreter {
public:
    explicit Interpreter(const PluginRegistry& plugins) : plugins_(plugins) {}

    void run(const std::string& code) {
        Memory memory(30000, 0);
        std::int64_t pointer = 0;
        std::size_t pc = 0;
        const auto brackets = find_brackets(code);
        const auto functions = find_functions(code);
        std::unordered_map<std::size_t, std::size_t> definitions;
        for (const auto& [id, function] : functions) {
            (void)id;
            definitions.emplace(function.start - 2, function.end);
        }

        std::vector<CallFrame> call_stack;
        std::optional<std::size_t> active_end;

        while (pc < code.size()) {
            const char command = code[pc];
            switch (command) {
            case '>':
                ++pointer;
                break;
            case '<':
                --pointer;
                break;
            case '+':
                cell(memory, pointer) = wrapped_increment(cell(memory, pointer));
                break;
            case '-':
                cell(memory, pointer) = wrapped_decrement(cell(memory, pointer));
                break;
            case '.':
                std::println(encode_utf8(cell(memory, pointer)));
                break;
            case ',':
                cell(memory, pointer) = read_input_character();
                break;
            case '[':
                if (cell(memory, pointer) == 0) {
                    pc = brackets.at(pc);
                }
                break;
            case ']':
                if (cell(memory, pointer) != 0) {
                    pc = brackets.at(pc);
                }
                break;
            case '@': {
                if (pc + 1 >= code.size() || !std::isdigit(
                        static_cast<unsigned char>(code[pc + 1]))) {
                    throw std::runtime_error("Function call '@' must be followed by a digit");
                }
                const int id = code[pc + 1] - '0';
                const auto found = functions.find(id);
                if (found == functions.end()) {
                    throw std::runtime_error("Function :" + std::to_string(id) +
                                             " not defined");
                }
                call_stack.push_back({pc + 2, active_end.value_or(code.size())});
                active_end = found->second.end;
                pc = found->second.start;
                continue;
            }
            case ':': {
                const auto definition = definitions.find(pc);
                if (definition != definitions.end()) {
                    pc = definition->second;
                } else if (active_end && pc == *active_end) {
                    if (call_stack.empty()) {
                        active_end.reset();
                    } else {
                        const CallFrame frame = call_stack.back();
                        call_stack.pop_back();
                        pc = frame.return_address;
                        active_end = frame.end == code.size()
                                         ? std::nullopt
                                         : std::optional<std::size_t>(frame.end);
                        continue;
                    }
                }
                break;
            }
            case '&':
                execute_external(code, pc, memory);
                break;
            default:
                break;
            }
            ++pc;

            if (pc >= code.size() && !call_stack.empty()) {
                const CallFrame frame = call_stack.back();
                call_stack.pop_back();
                pc = frame.return_address;
                active_end = frame.end == code.size()
                                 ? std::nullopt
                                 : std::optional<std::size_t>(frame.end);
            }
        }
    }

private:
    const PluginRegistry& plugins_;

    static std::int64_t& cell(Memory& memory, std::int64_t pointer) {
        if (pointer < -static_cast<std::int64_t>(memory.size()) ||
            pointer >= static_cast<std::int64_t>(memory.size())) {
            throw std::runtime_error("Brainfuck memory pointer is out of bounds");
        }
        if (pointer < 0) {
            pointer += static_cast<std::int64_t>(memory.size());
        }
        return memory[static_cast<std::size_t>(pointer)];
    }

    static std::int64_t wrapped_increment(std::int64_t value) {
        const std::int64_t result = (value % 256 + 1) % 256;
        return result < 0 ? result + 256 : result;
    }

    static std::int64_t wrapped_decrement(std::int64_t value) {
        const std::int64_t result = (value % 256 + 255) % 256;
        return result < 0 ? result + 256 : result;
    }

    static std::int64_t read_input_character() {
        std::string line;
        if (!std::getline(std::cin, line)) {
            throw std::runtime_error("End of input while reading Brainfuck input");
        }
        if (line.empty()) {
            throw std::runtime_error("Input line is empty");
        }
        std::size_t width = 0;
        return decode_utf8(line, 0, width);
    }

    static std::unordered_map<std::size_t, std::size_t>
    find_brackets(const std::string& code) {
        std::unordered_map<std::size_t, std::size_t> brackets;
        std::vector<std::size_t> stack;
        for (std::size_t index = 0; index < code.size(); ++index) {
            if (code[index] == '[') {
                stack.push_back(index);
            } else if (code[index] == ']') {
                if (stack.empty()) {
                    throw std::runtime_error("Unmatched ']' at position " +
                                             std::to_string(index));
                }
                const std::size_t start = stack.back();
                stack.pop_back();
                brackets[start] = index;
                brackets[index] = start;
            }
        }
        if (!stack.empty()) {
            throw std::runtime_error("Unmatched '[' at position " +
                                     std::to_string(stack.back()));
        }
        return brackets;
    }

    static std::unordered_map<int, Function> find_functions(const std::string& code) {
        std::unordered_map<int, Function> functions;
        std::size_t index = 0;
        while (index < code.size()) {
            if (code[index] != ':') {
                ++index;
                continue;
            }
            if (index + 1 >= code.size() ||
                !std::isdigit(static_cast<unsigned char>(code[index + 1]))) {
                throw std::runtime_error("Function definition ':' must be followed by a digit");
            }
            const int id = code[index + 1] - '0';
            const std::size_t start = index + 2;
            const std::size_t end = code.find(':', start);
            if (end == std::string::npos) {
                throw std::runtime_error("Function :" + std::to_string(id) +
                                         " not closed with ':'");
            }
            functions[id] = {start, end};
            index = end + 1;
        }
        return functions;
    }

    void execute_external(const std::string& code, std::size_t& pc, Memory& memory) const {
        ++pc;
        const std::size_t name_start = pc;
        while (pc < code.size()) {
            const unsigned char character = static_cast<unsigned char>(code[pc]);
            if (!std::isalnum(character) && character != '_') {
                break;
            }
            ++pc;
        }
        const std::string name = code.substr(name_start, pc - name_start);

        while (pc < code.size() &&
               std::isspace(static_cast<unsigned char>(code[pc]))) {
            ++pc;
        }

        std::vector<std::int64_t> arguments;
        while (pc < code.size() &&
               std::isdigit(static_cast<unsigned char>(code[pc]))) {
            std::int64_t value = 0;
            while (pc < code.size() &&
                   std::isdigit(static_cast<unsigned char>(code[pc]))) {
                const int digit = code[pc] - '0';
                if (value > (std::numeric_limits<std::int64_t>::max() - digit) / 10) {
                    throw std::runtime_error("External function argument is too large");
                }
                value = value * 10 + digit;
                ++pc;
            }
            arguments.push_back(value);
            while (pc < code.size() &&
                   std::isspace(static_cast<unsigned char>(code[pc]))) {
                ++pc;
            }
        }

        plugins_.call(name, memory, arguments);
        --pc;
    }
};

} // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        std::cerr << "Usage: pybrain [filename] [plugin-folder]\n";
        return 2;
    }

    try {
        SourceLoader source_loader;
        const std::string code = source_loader.load(argv[1]);
        PluginRegistry plugins;
        plugins.load(argc > 2 ? fs::path(argv[2]) : fs::path("python"));
        Interpreter interpreter(plugins);
        interpreter.run(code);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "pybrain: " << error.what() << '\n';
        return 1;
    }
}
