#pragma once

#include "PyBase.h"

#include <wtf/MallocSpan.h>

namespace JSC::Py {

// list.sort(): makes the same comparisons, in the same order, as the reference implementation.
template<typename Item, typename IsLess, typename HasFailed>
class TimSort {
public:
    TimSort(const IsLess& isLess, const HasFailed& hasFailed) : isLess(isLess), hasFailed(hasFailed) { }

    void sort(Item* items, ssize size)
    {
        int shift = 0;
        while (size >> shift >= 64)
            ++shift;
        ssize accumulator = 0;
        for (ssize start = 0, n; start < size && !hasFailed(); start += n) {
            n = countRun(items + start, size - start);
            accumulator += size;
            ssize minRun = accumulator >> shift;
            accumulator &= (1LL << shift) - 1;
            if (n < minRun) {
                ssize forced = std::min(minRun, size - start);
                binarySort(items + start, forced, std::exchange(n, forced));
            }
            if (!pending.isEmpty()) {
                int power = powerOf(pending.last().base - items, pending.last().length, n, size);
                while (pending.size() > 1 && pending[pending.size() - 2].power > power)
                    mergeAt(pending.size() - 2);
                pending.last().power = power;
            }
            pending.append({ items + start, n, 0 });
        }
        while (pending.size() > 1) {
            size_t i = pending.size() - 2;
            mergeAt(i - (i && pending[i - 1].length < pending[i + 1].length));
        }
    }

private:
    static void move(Item* destination, const Item* source, ssize count) { memmove(static_cast<void*>(destination), source, count * sizeof(Item)); }

    void binarySort(Item* a, ssize n, ssize sorted)
    {
        for (; sorted < n; ++sorted) {
            ssize left = 0;
            ssize right = sorted;
            Item pivot = a[sorted];
            do {
                ssize middle = (left + right) >> 1;
                if (isLess(pivot, a[middle]))
                    right = middle;
                else
                    left = middle + 1;
            } while (left < right);
            TRY_VOID(!hasFailed());
            move(a + left + 1, a + left, sorted - left);
            a[left] = pivot;
        }
    }

    ssize countRun(Item* a, ssize remaining)
    {
        ssize n = 1;
        auto extendAscending = [&] {
            while (n < remaining && !isLess(a[n], a[n - 1]))
                ++n;
        };
        extendAscending();
        if (n == remaining || (n > 1 && isLess(a[0], a[n - 1])) || hasFailed())
            return n;
        std::reverse(a, a + n);
        ssize equal = 0;
        auto reverseEqual = [&] { std::reverse(a + n - std::exchange(equal, 0) - 1, a + n); };
        for (++n; n < remaining; ++n) {
            if (isLess(a[n], a[n - 1]))
                reverseEqual();
            else if (isLess(a[n - 1], a[n]))
                break;
            else
                ++equal;
        }
        TRY_OR(return n, !hasFailed());
        reverseEqual();
        std::reverse(a, a + n);
        extendAscending();
        return n;
    }

    // The number of leading items that go before the key.
    ssize gallop(const Item* a, ssize n, ssize hint, const auto& goesBefore)
    {
        ssize last = 0;
        ssize offset = 1;
        if (goesBefore(a[hint])) {
            for (; offset < n - hint && goesBefore(a[hint + offset]); offset = (offset << 1) + 1)
                last = offset;
            offset = std::min(offset, n - hint) + hint;
            last += hint;
        } else {
            for (; offset < hint + 1 && !goesBefore(a[hint - offset]); offset = (offset << 1) + 1)
                last = offset;
            offset = hint - std::exchange(last, hint - std::min(offset, hint + 1));
        }
        for (++last; last < offset;) {
            ssize middle = last + ((offset - last) >> 1);
            if (goesBefore(a[middle]))
                last = middle + 1;
            else
                offset = middle;
        }
        return offset;
    }
    ssize gallopLeft(Item key, const Item* a, ssize n, ssize hint) { return gallop(a, n, hint, [&](const Item& item) { return isLess(item, key); }); }
    ssize gallopRight(Item key, const Item* a, ssize n, ssize hint) { return gallop(a, n, hint, [&](const Item& item) { return !isLess(key, item); }); }

    Item* copyToTemporary(const Item* items, ssize count)
    {
        if (temporary.span().size() < static_cast<size_t>(count))
            temporary = MallocSpan<Item>::malloc(count * sizeof(Item));
        move(temporary.mutableSpan().data(), items, count);
        return temporary.mutableSpan().data();
    }

    void mergeLow(Item* destination, ssize na, Item* b, ssize nb)
    {
        Item* a = copyToTemporary(destination, na);
        auto takeA = [&](ssize k) { move(std::exchange(destination, destination + k), std::exchange(a, a + k), k); return (na -= k) <= 1; };
        auto takeB = [&](ssize k) { move(std::exchange(destination, destination + k), std::exchange(b, b + k), k); return !(nb -= k); };
        if (!takeB(1) && na != 1)
            mergeLoop([&] { return !isLess(*b, *a); }, takeA, takeB, [&] { return gallopRight(*b, a, na, 0); }, [&] { return gallopLeft(*a, b, nb, 0); });
        if (na && !hasFailed())
            takeB(nb);
        takeA(na);
    }

    void mergeHigh(Item* a, ssize na, Item* original, ssize nb)
    {
        Item* b = copyToTemporary(original, nb);
        Item* end = original + nb;
        auto takeA = [&](ssize k) { move(end -= k, a + (na -= k), k); return !na; };
        auto takeB = [&](ssize k) { move(end -= k, b + (nb -= k), k); return nb <= 1; };
        if (!takeA(1) && nb != 1)
            mergeLoop([&] { return isLess(b[nb - 1], a[na - 1]); }, takeA, takeB, [&] { return na - gallopRight(b[nb - 1], a, na, na - 1); }, [&] { return nb - gallopLeft(a[na - 1], b, nb, nb - 1); });
        if (nb && !hasFailed())
            takeA(na);
        takeB(nb);
    }

    ALWAYS_INLINE void mergeLoop(const auto& aIsNext, const auto& takeA, const auto& takeB, const auto& runOfA, const auto& runOfB)
    {
        while (true) {
            ssize aCount = 0;
            ssize bCount = 0;
            do {
                bool isA = aIsNext();
                TRY_VOID(!hasFailed());
                if (isA) {
                    if (takeA(1))
                        return;
                    ++aCount;
                    bCount = 0;
                } else {
                    if (takeB(1))
                        return;
                    ++bCount;
                    aCount = 0;
                }
            } while (aCount + bCount < minGallop);
            ++minGallop;
            do {
                minGallop -= minGallop > 1;
                if ((aCount = runOfA(), hasFailed()) || takeA(aCount) || takeB(1) || (bCount = runOfB(), hasFailed()) || takeB(bCount) || takeA(1))
                    return;
            } while (aCount >= 7 || bCount >= 7);
            ++minGallop;
        }
    }

    void mergeAt(size_t i)
    {
        auto [a, na, unused] = pending[i];
        Item* b = pending[i + 1].base;
        ssize nb = pending[i + 1].length;
        pending[i].length = na + nb;
        pending.removeAt(i + 1);
        ssize k = gallopRight(*b, a, na, 0);
        a += k;
        if (!(na -= k) || !(nb = gallopLeft(a[na - 1], b, nb, nb - 1)) || hasFailed())
            return;
        na <= nb ? mergeLow(a, na, b, nb) : mergeHigh(a, na, b, nb);
    }

    static int powerOf(ssize start, ssize n1, ssize n2, ssize n)
    {
        ssize a = 2 * start + n1;
        ssize b = a + n1 + n2;
        for (int result = 1;; ++result, a <<= 1, b <<= 1) {
            if (a >= n) {
                a -= n;
                b -= n;
            } else if (b >= n)
                return result;
        }
    }

    struct Run {
        Item* base;
        ssize length;
        int power;
    };
    const IsLess& isLess;
    const HasFailed& hasFailed;
    ssize minGallop { 7 };
    Vector<Run, 16> pending;
    MallocSpan<Item> temporary;
};

template<typename Item, typename IsLess, typename HasFailed> void timSort(std::span<Item> items, const IsLess& isLess, const HasFailed& hasFailed) { TimSort<Item, IsLess, HasFailed>(isLess, hasFailed).sort(items.data(), items.size()); }

} // namespace JSC::Py
