mint_add_library(mint_core
    glob.cpp
    plan.cpp
    session.cpp
    summary.cpp
    text.cpp
    worker_group.cpp
)
target_link_libraries(mint_core PUBLIC Threads::Threads)

# Consumers parse the same UTF-8 headers, even when their Windows system code page is different.
# 宿主也会解析同一批 UTF-8 头文件，即使 Windows 系统代码页不同也应使用相同的编码。
if(MSVC)
    target_compile_options(mint_core INTERFACE "$<$<COMPILE_LANGUAGE:CXX>:/utf-8>")
endif()
