
#pragma once

#include <cstddef>
#include <cstdint>

#include "codegen/CodeGen.hpp"

// vector without type information
class Vector {
public:
    using size_type = size_t;

    static const size_type defaultCount = 2;

    Vector(size_type elementSize);

    Vector(size_type elementSize, size_type reserveCount);

    ~Vector();

    size_type getElementSize() const { return _elementSize; }

    void push_back(const void * ptr);

    void * reserve_back();

    /// Makes room for count elements, so that appending up to count elements does not move the array
    void reserve(size_type count);

    size_type capacity() const { return _capacity; }

    void pop_back();

    void * operator[](size_type index);
    const void * operator[](size_type index) const;

    void * at(size_type index);
    const void * at(size_type index) const;

    /// as at(), the interface of PagedColumn for writes
    void * mutableAt(size_type index) { return at(index); }
    void * mutableBack() { return back(); }

    void * front();
    const void * front() const;

    void * back();
    const void * back() const;

    size_type size();

    bool empty();

private:
    size_type _elementSize;
    size_type _elementCount = 0;
    size_type _capacity;
    size_type _arraySize;
    uint8_t * _array;
};

cg_voidptr_t genVectoBackCall(cg_voidptr_t vector);
