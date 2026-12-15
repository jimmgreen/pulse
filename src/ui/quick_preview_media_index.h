#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace pulse::ui {

// Row classifications live as long as the immutable listing, not as long as
// its current selection. Small prefix blocks bound rank work in every paint.
class QuickPreviewMediaIndex {
public:
    void Reserve(size_t n) { kinds_.reserve(n); }
    void Append(uint8_t kind) {
        if (kinds_.size() % kBlock == 0) prefix_.push_back(count_);
        kinds_.push_back(kind);
        if (kind == 1 || kind == 2) ++count_[kind - 1];
    }
    int Size() const { return static_cast<int>(kinds_.size()); }
    int Kind(int row) const { return row >= 0 && row < Size() ? kinds_[row] : 0; }
    int Count(int filter) const { return FilterCount(count_, filter); }
    int Rank(int row, int filter) const {
        const int kind = Kind(row);
        if (!kind || (filter != 0 && kind != filter)) return 0;
        const size_t block = static_cast<size_t>(row) / kBlock;
        int rank = FilterCount(prefix_[block], filter);
        for (size_t i = block * kBlock; i <= static_cast<size_t>(row); ++i)
            if (kinds_[i] && (!filter || kinds_[i] == filter)) ++rank;
        return rank;
    }
    void Bind(const std::shared_ptr<const void>& snapshot, const std::shared_ptr<const void>& order,
              const std::wstring& directory) {
        snapshot_ = snapshot;
        order_ = order;
        directory_ = directory;
    }
    bool Matches(const std::shared_ptr<const void>& snapshot, const std::shared_ptr<const void>& order,
                 const std::wstring& directory, int count) const {
        // An expired filtered view is not the same as an unfiltered (null) one.
        return snapshot && count == Size() && snapshot_.lock() == snapshot && directory_ == directory &&
               !order_.owner_before(order) && !order.owner_before(order_);
    }
private:
    static constexpr size_t kBlock = 128;
    static int FilterCount(const std::array<int, 2>& counts, int filter) {
        return filter == 0 ? counts[0] + counts[1] : (filter == 1 || filter == 2 ? counts[filter - 1] : 0);
    }
    std::weak_ptr<const void> snapshot_, order_;
    std::wstring directory_;
    std::vector<uint8_t> kinds_;
    std::vector<std::array<int, 2>> prefix_;
    std::array<int, 2> count_{};
};

} // namespace pulse::ui
