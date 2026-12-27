#pragma once
namespace action75 {
// Completed returns ownership exactly once; Pending reserves the same
// frame without queueing a copy. Failed ends the current worker session.
enum class FrameHandoff { Completed, Pending, Failed };
} // namespace action75
