#pragma once

/**
 * @file opcode.hpp
 * @brief Bytecode instruction definitions
 */

#include "../config.hpp"
#include <string>

namespace Zepra::Bytecode {

/**
 * @brief Bytecode opcodes
 *
 * Operands that index the constant pool (names, functions, module paths)
 * are 16-bit, big-endian; OP_CONSTANT is the one-byte short form.
 */
enum class Opcode : uint8 {
    // Stack manipulation
    OP_NOP = 0x00,
    OP_POP,
    OP_DUP,
    OP_SWAP,
    
    // Constants
    OP_CONSTANT,        // Push constant from pool
    OP_CONSTANT_LONG,   // Push constant (wide index)
    OP_NIL,            // Push null
    OP_TRUE,           // Push true
    OP_FALSE,          // Push false
    OP_ZERO,           // Push 0
    OP_ONE,            // Push 1
    
    // Arithmetic
    OP_ADD,
    OP_SUBTRACT,
    OP_MULTIPLY,
    OP_DIVIDE,
    OP_MODULO,
    OP_POWER,
    OP_NEGATE,
    OP_INCREMENT,
    OP_DECREMENT,
    
    // Bitwise
    OP_BITWISE_AND,
    OP_BITWISE_OR,
    OP_BITWISE_XOR,
    OP_BITWISE_NOT,
    OP_LEFT_SHIFT,
    OP_RIGHT_SHIFT,
    OP_UNSIGNED_RIGHT_SHIFT,
    
    // Comparison
    OP_EQUAL,
    OP_STRICT_EQUAL,
    OP_NOT_EQUAL,
    OP_STRICT_NOT_EQUAL,
    OP_LESS,
    OP_LESS_EQUAL,
    OP_GREATER,
    OP_GREATER_EQUAL,
    
    // Logical
    OP_NOT,
    OP_AND,            // Short-circuit and (jumps)
    OP_OR,             // Short-circuit or (jumps)
    OP_NULLISH,        // Nullish coalescing (??)
    
    // Type operations
    OP_TYPEOF,
    OP_INSTANCEOF,
    OP_IN,
    
    // Variables
    OP_GET_LOCAL,
    OP_SET_LOCAL,
    OP_GET_GLOBAL,
    OP_SET_GLOBAL,
    OP_DEFINE_GLOBAL,
    OP_GET_UPVALUE,
    OP_SET_UPVALUE,
    OP_CLOSE_UPVALUE,
    
    // Properties
    OP_GET_PROPERTY,
    OP_SET_PROPERTY,
    OP_GET_ELEMENT,
    OP_SET_ELEMENT,
    OP_DELETE_PROPERTY,
    
    // Objects & Arrays
    OP_CREATE_OBJECT,
    OP_CREATE_ARRAY,   // u16 count: [e0..en-1] -> [array]
    OP_INIT_PROPERTY,
    OP_INIT_ELEMENT,   // [array, value] -> [array] (appends)
    OP_SPREAD,         // [array, iterable] -> [array] (appends every item)
    
    // Control flow
    OP_JUMP,
    OP_JUMP_IF_FALSE,
    OP_JUMP_IF_TRUE,
    OP_JUMP_IF_NIL,
    OP_LOOP,           // Backwards jump
    
    // Switch support
    OP_SWITCH,
    OP_CASE,
    
    // Functions
    OP_CALL,
    OP_CALL_METHOD,
    OP_RETURN,
    OP_CLOSURE,
    
    // Construction
    OP_NEW,
    
    // Classes (ES6)
    OP_INHERIT,         // Set up prototype chain for class extends
    OP_DEFINE_METHOD,   // Add method to prototype
    OP_DEFINE_STATIC,   // Add static method to class
    OP_DEFINE_GETTER,   // Define getter property
    OP_DEFINE_SETTER,   // Define setter property
    OP_SUPER_CALL,      // Call super constructor
    OP_SUPER_GET,       // u16 name: [this, base] -> [base.name read with this as receiver]
    
    // Exception handling
    OP_THROW,
    OP_TRY_BEGIN,
    OP_TRY_END,
    OP_CATCH,
    OP_FINALLY,
    
    // Iterators
    OP_GET_ITERATOR,   // [iterable] -> [iterator]
    OP_ITERATOR_NEXT,  // u16 exit offset: [iterator] -> [value], or [] and jump when done
    OP_FOR_IN,
    OP_FOR_OF,
    
    // Generators/Async
    OP_YIELD,
    OP_AWAIT,
    
    // Debug
    OP_DEBUGGER,
    OP_LINE,           // Source line info
    
    // Modules
    OP_IMPORT,         // Load module, push exports object
    OP_EXPORT,         // Register exported value
    OP_IMPORT_BINDING, // Bind imported name to local
    
    // Appended so existing opcode numbers do not change
    OP_DUP2,           // [a, b]       -> [a, b, a, b]
    OP_DUP_X1,         // [a, b]       -> [b, a, b]
    OP_DUP_X2,         // [a, b, c]    -> [c, a, b, c]
    OP_PICK,           // u8 n: copies the value n below the top to the top
    OP_TO_NUMBER,      // Unary +
    OP_DELETE_ELEMENT, // [obj, key] -> [bool]
    OP_CALL_WITH_THIS, // u8 argc: [this, fn, args...] -> [result]
    OP_CALL_SPREAD,    // [this, fn, argsArray] -> [result]
    OP_NEW_SPREAD,     // [ctor, argsArray] -> [object]
    OP_SUPER_APPLY,    // [argsArray, this, superclass] -> [result]
    OP_OBJECT_REST,    // u8 n: [source, key1..keyn] -> [copy of source without those keys]
    OP_GET_CALLEE,     // Pushes the running function (a named function expression's own name)
    OP_DEFINE_MEMBER,  // u8 MemberFlags: [target, key, fn] -> [target]; class members, literal accessors
    OP_GET_SUPER_BASE, // u8 SuperBase: [method] -> [parent constructor, or home object's prototype]
    OP_OBJECT_SPREAD,  // [obj, source] -> [obj] with source's own enumerable properties copied
    OP_SET_FIELD_INIT, // [ctor, initializer] -> [ctor]
    OP_INIT_FIELDS,    // [this, ctor] -> [result]: runs ctor's field initializer on this, if any
    OP_GET_GLOBAL_TYPEOF, // u16 name: like OP_GET_GLOBAL, but undefined (not a ReferenceError) when undeclared
    OP_DECLARE_GLOBAL,    // u16 name: a script's hoisted `var`; defines it as undefined unless it exists
    OP_DECLARE_LEXICAL,   // u16 name: a script's top-level let/const/class, uninitialized until its INIT
    OP_INIT_LEXICAL,      // u16 name: [value] -> []; initializes a top-level let/class binding
    OP_INIT_CONST,        // u16 name: [value] -> []; initializes a top-level const binding
    OP_NEW_TARGET,        // pushes new.target: the running function when called by new, else undefined
    OP_WIDE,              // prefix: the next instruction's first u16 operand (a constant
                          // index) is a u32 instead; only emitted past 65535 constants

    OP_TO_NUMERIC,        // [x] -> [ToNumeric(x)]: a number, or a BigInt as it is (x++ / x--)
    OP_SUPER_SET,         // [this, base, key, value] -> [value]: super[key] = value (a setter
                          // on base runs with this; otherwise the property is set on this)

    OP_FRESH_BINDINGS,    // u16 slot: closures over the locals from slot on keep the current
                          // values; later ones share new variables (each turn of for (let ...))
    OP_RESUMED,           // u16 locals: [value] -> [value, false] after a yield; when return()
                          // resumed the generator: [value, true], temporaries above locals dropped
    OP_ITERATOR_CLOSE,    // [iterator] -> []: its return() runs unless it is done
    OP_ITERATOR_VALUE,    // [iterator] -> [its next value, or undefined when done]

    // Async iteration: each of these leaves what an OP_AWAIT after it waits for
    OP_GET_ASYNC_ITERATOR,    // [iterable] -> [iterator]
    OP_ASYNC_ITERATOR_NEXT,   // [iterator] -> [what its next() returned]
    OP_ASYNC_ITERATOR_DONE,   // i32 exit offset: [awaited result, iterator] -> [value], or [] and jump when done
    OP_ASYNC_ITERATOR_RETURN, // [iterator] -> [what its return() returned, true], or [undefined, false] when
                              // it is done or has none
    OP_CHECK_ITERATOR_RESULT, // [x] -> [x]: a TypeError unless x is an object
    OP_ASYNC_DELEGATE_START,  // yield* in an async generator: [iterable] -> [undefined], the first value to send
    OP_ASYNC_DELEGATE_CALL,   // [received] -> [what the inner next/throw/return returned]
    OP_ASYNC_DELEGATE_RESULT, // [awaited result] -> [value, done]
    OP_INITIAL_YIELD,         // [] -> [value]: a generator's parameters are ready; its body waits for next()

    // let, const and class in a function or block. The checked forms throw a
    // ReferenceError while the variable's declaration has not run; the
    // compiler uses them only where it may not have
    OP_UNINITIALIZED,         // [] -> [the value of a variable before its declaration]
    OP_GET_LOCAL_CHECKED,     // u16 slot
    OP_SET_LOCAL_CHECKED,     // u16 slot
    OP_GET_UPVALUE_CHECKED,   // u16 slot
    OP_SET_UPVALUE_CHECKED,   // u16 slot

    // GlobalDeclarationInstantiation / EvalDeclarationInstantiation of a
    // script or of eval code (ECMA-262 16.1.7, 19.2.1.3). The checks of every
    // name come first, so a script that may not run declares nothing
    OP_CHECK_GLOBAL_VAR,            // u16 name: SyntaxError over a let/const/class, TypeError when it cannot be made
    OP_CHECK_GLOBAL_FUNCTION,       // u16 name: the same for a top-level function declaration
    OP_CHECK_GLOBAL_LEXICAL,        // u16 name: SyntaxError when a script's let/const/class name is taken (a
                                    // let/const/class, a var, or a property that cannot be removed)
    OP_DECLARE_GLOBAL_FUNCTION,     // u16 name: [fn] -> []; CreateGlobalFunctionBinding
    // Annex B.3.3: a function declared in a block of sloppy code is also a var
    OP_DECLARE_GLOBAL_BLOCK_FUNCTION,  // u16 name: the var, undefined, unless a let/const/class has the name
    OP_SET_GLOBAL_BLOCK_FUNCTION,      // u16 name: [fn] -> []; the var takes the block's function, if it was made

    OP_REQUIRE_OBJECT,        // [x] -> [x]: a TypeError when x is undefined or null (RequireObjectCoercible)
    // with (object) body: the object is kept in a hidden local, and each name
    // used in the body asks it first
    OP_TO_OBJECT,             // [x] -> [ToObject(x)]: a TypeError when x is undefined or null
    OP_WITH_HAS,              // u16 name: [object] -> [object, bool]: the object has the name as a
                              // property and its @@unscopables does not hide it (ECMA-262 9.1.1.2.1)
    OP_THROW_UNINITIALIZED,   // u16 name: ReferenceError, a parameter read by the default of an earlier one
    // A derived class's constructor: `this` is bound when super() returns
    // (ECMA-262 9.1.1.3.1 BindThisValue, 9.1.1.3.4 GetThisBinding). A hidden
    // local of the constructor says whether it has.
    OP_CHECK_THIS,            // u8 mode: [called] -> []; mode 0: a ReferenceError unless super() returned,
                              // mode 1: a ReferenceError when it returned before (a second super())
    OP_DERIVED_RETURN,        // [value, called] -> [value]: an object passes; undefined needs super() to
                              // have returned (ReferenceError); anything else is a TypeError (10.2.2 [[Construct]])

    // Sloppy code's `this` (OrdinaryCallBindThis, ECMA-262 10.2.1.2): undefined
    // and null are the global object, another primitive is its wrapper object
    OP_SLOPPY_THIS,           // [x] -> [x']; the compiler stores x' back, so the wrapper is made once
    // A parameter of a sloppy function with a simple parameter list: its
    // mapped arguments object (10.4.4) follows the assignment
    OP_SET_PARAMETER,         // u16 slot: as OP_SET_LOCAL, and arguments[slot - 1] takes the value
    // eval(...) written as a call of the name `eval` (13.3.6.1): a direct eval
    // when the callee is %eval%, else an ordinary call
    OP_DIRECT_EVAL,           // u16 scope, u8 argc: [callee, args...] -> [result]; `scope` is the constant
                              // describing the variables in scope at the call; argc 255: one array of arguments
    OP_NEW_SCOPE_OBJECT,      // [] -> [object without prototype]: holds the vars a direct eval adds to a function

    OP_TO_STRING,             // [x] -> [ToString(x)]: a template literal's substitution (toString
                              // before valueOf; a TypeError for a Symbol)
    OP_THROW_CONST_ASSIGN,    // u16 name: throws the TypeError of an assignment to a const

    OP_WITH_RECEIVER,         // [object] -> [this]: of a function found by OP_WITH_HAS; undefined for a
                              // scope object of OP_NEW_SCOPE_OBJECT, else the with object
    OP_PROPERTY_KEY,          // [x] -> [ToPropertyKey(x)]: a string, number or symbol
    OP_DUP2_REFERENCE,        // [base, x] -> [base, key, base, key]: obj[x] that is read, then written: x becomes
                              // a key once; a TypeError first when base is undefined or null
    OP_SUPER_ELEMENT,         // u8 keep: [this, base, key] -> [value], or [this, base, key, value] when kept
    OP_SUPER_UPDATE,          // u8 SuperUpdateFlags: [this, base, key] -> [result]: super[key]++ and the like
    OP_SET_FUNCTION_NAME,     // [key, fn] -> [key, fn]: an anonymous function takes its computed key as its name
    OP_SET_STATIC_HOME,       // [class, fn] -> [class, fn]: super in fn means the class's parent
    OP_THROW_REFERENCE,       // u16 message: throws a ReferenceError
    OP_DELETE_GLOBAL,         // u16 name: [] -> [bool]: delete of a name that no function around declares
    OP_CAUGHT_MUTED,          // [] -> [bool]: right after OP_CATCH: who threw it has muted errors
    OP_RETHROW,               // [exception, bool of OP_CAUGHT_MUTED] -> []: it goes on after a finally, as whose it was

    // End marker
    OP_END
};

/// OP_SUPER_UPDATE flags
enum SuperUpdateFlags : uint8_t {
    SUPER_DECREMENT = 1,   // --, else ++
    SUPER_PREFIX = 2,      // the result is the new value, else the old one
};

/// OP_DEFINE_MEMBER flags
enum MemberFlags : uint8_t {
    MEMBER_GETTER = 1 << 0,
    MEMBER_SETTER = 1 << 1,
    MEMBER_ON_TARGET = 1 << 2,   // Define on the target itself, not a function target's prototype
    MEMBER_ENUMERABLE = 1 << 3,  // Object literal members are; class members are not
};

/// OP_GET_SUPER_BASE operand
enum SuperBase : uint8_t {
    SUPER_CONSTRUCTOR = 0,  // super(...): the parent class
    SUPER_PROPERTY = 1,     // super.x: the home object's prototype
};

/**
 * @brief Get the name of an opcode
 */
const char* opcodeName(Opcode op);

/**
 * @brief Get the number of operand bytes for an opcode
 */
int opcodeOperandCount(Opcode op);

/**
 * @brief Get stack effect of an opcode (how it changes stack size)
 */
int opcodeStackEffect(Opcode op);

} // namespace Zepra::Bytecode
