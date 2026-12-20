# Tree Compare

Select exactly two ordinary filesystem folders and use **Compare two folders by content**.
A cancellable host task recursively compares relative names and primary file streams.
It never writes files. The completion notice is suppressed after a selection change.
Links, offline placeholders, sharing violations, ambiguous names and traversal limits
are reported as incomplete. This is a live scan without snapshot isolation.
The helper does not compare security descriptors, alternate streams or timestamps in content mode.
Use the visit callback to receive individual differences. For a fast view-only comparison see folder_compare.hpp.
