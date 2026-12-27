add_executable(sediment_tests status_test.cpp coding_test.cpp arena_test.cpp skiplist_test.cpp internal_key_test.cpp memtable_test.cpp crc32c_test.cpp file_test.cpp wal_test.cpp wal_reader_test.cpp recovery_test.cpp block_builder_test.cpp block_reader_test.cpp table_builder_test.cpp table_reader_test.cpp table_iterator_test.cpp filename_test.cpp merging_iterator_test.cpp db_iterator_test.cpp db_test.cpp db_oracle_test.cpp version_edit_test.cpp manifest_test.cpp)
target_link_libraries(sediment_tests PRIVATE sediment sediment_warnings GTest::gtest_main)
gtest_discover_tests(sediment_tests)
