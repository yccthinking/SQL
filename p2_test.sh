#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")"

tests=(
  b_plus_tree_insert_test
  b_plus_tree_sequential_scale_test
  b_plus_tree_delete_test
  b_plus_tree_concurrent_test
)

bash ./build_experiment.sh --target "${tests[@]}" b_plus_tree_contention_test
for test_target in "${tests[@]}"; do
  "./build/test/${test_target}" --gtest_also_run_disabled_tests
done
./build/test/b_plus_tree_contention_test
