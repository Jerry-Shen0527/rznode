#pragma once

#include <nodes/core/def/node_def.hpp>

#include <cmath>
#include <map>
#include <vector>

RUZINO_NAMESPACE_OPEN_SCOPE

// Small expression trace for pure float nodes. The same callable runs with
// native floats at cook time and symbolic scalars at graph compilation time.
// No Python objects or AD runtime are needed in the editor or node DLLs.
struct ScalarProgram {
    struct Instruction {
        std::string op;
        int a = -1, b = -1;
        std::string socket;
    };
    std::vector<Instruction> code;
    std::vector<Instruction> reverse;
    std::map<std::string, int> gradients;
    std::string output;
    int result = -1;

    struct Value {
        ScalarProgram& program;
        int index;

        Value binary(const char* op, Value rhs) const
        {
            return program.emit({ op, index, rhs.index });
        }
        Value operator+(Value b) const { return binary("add", b); }
        Value operator-(Value b) const { return binary("sub", b); }
        Value operator*(Value b) const { return binary("mul", b); }
        Value operator/(Value b) const { return binary("div", b); }
        Value operator-() const { return program.emit({ "neg", index }); }
        friend Value sin(Value a) { return a.program.emit({ "sin", a.index }); }
        friend Value cos(Value a) { return a.program.emit({ "cos", a.index }); }
    };

    Value emit(Instruction instruction)
    {
        code.push_back(std::move(instruction));
        return { *this, static_cast<int>(code.size() - 1) };
    }

    template<class Formula>
    void trace(const char* name, Formula formula)
    {
        output = name;
        result = formula([this](const char* socket) {
            return emit({ "input", -1, -1, socket });
        }).index;
    }

    template<class Formula, class Vjp>
    void trace(const char* name, Formula formula, Vjp vjp)
    {
        trace(name, formula);
        ScalarProgram adjoint;
        vjp([&](const char* socket) {
                return adjoint.emit({ "input", -1, -1, socket });
            },
            adjoint.emit({ "output" }),
            adjoint.emit({ "seed" }),
            [&](const char* socket, Value value) {
                if (!gradients.emplace(socket, value.index).second)
                    throw std::invalid_argument("Duplicate input gradient");
            });
        reverse = std::move(adjoint.code);
    }
};

// Keep the optional export with its own executor. Existing NodeTypeInfo
// layout and ordinary plugins stay unchanged.
struct DifferentiableExecution {
    ExecFunction execute;
    std::function<void(ScalarProgram&)> trace;
    bool operator()(ExeParams params) const { return execute(params); }
};

RUZINO_NAMESPACE_CLOSE_SCOPE

#ifndef CGHW_STUDENT_NAME
#define RZ_DIFF_SYMBOL(name) node_differentiable_##name
#else
#define RZ_DIFF_SYMBOL(name) PASTE(node_differentiable_##name##_, CGHW_STUDENT_NAME)
#endif

#define NODE_DIFFERENTIABLE_FUNCTION(name, output, formula, ...)             \
    static constexpr auto node_formula_##name = formula;                      \
    NODE_EXECUTION_FUNCTION(name)                                             \
    {                                                                         \
        params.set_output<float>(output, node_formula_##name(                 \
            [&](const char* socket) { return params.get_input<float>(socket); })); \
        return true;                                                          \
    }                                                                         \
    RUZINO_EXPORT void RZ_DIFF_SYMBOL(name)(ScalarProgram& program)             \
    {                                                                         \
        program.trace(output, node_formula_##name __VA_OPT__(,) __VA_ARGS__); \
    }
