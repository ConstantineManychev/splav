// CHECK-LABEL: func.func @sum(
// CHECK-SAME: %[[LEFT:.*]]: i32, %[[RIGHT:.*]]: i32) -> i32
// CHECK-NEXT: %[[SUM:.*]] = splav.add %[[LEFT]], %[[RIGHT]] {is_signed = true, place = "sum:1:1", type_name = "i32"} : i32
// CHECK-NEXT: return %[[SUM]] : i32
func.func @sum(%left: i32, %right: i32) -> i32 {
  %sum = splav.add %left, %right {is_signed = true, place = "sum:1:1", type_name = "i32"} : i32
  return %sum : i32
}

// CHECK-LABEL: func.func @count(
// CHECK: splav.loop {
// CHECK: splav.condition
// CHECK: } do {
// CHECK: splav.if
// CHECK: splav.break 0
// CHECK: } else {
// CHECK: splav.yield
// CHECK: } step {
// CHECK: splav.return
func.func @count(%more: i1) {
  splav.loop {
    splav.condition %more
  } do {
    splav.if %more {
      splav.break 0
    } else {
      splav.yield
    }
    splav.yield
  } step {
    splav.yield
  }
  splav.return
}
