# linux specific target definitions

# Using newer c++ compilers / features on older distros causes runtime dyn link errors.
# 這兩個旗標本來就對所有 Linux 建置生效。可攜版沿用，不另外包一層，OFF 的連結行才不會變。
list(APPEND SUNSHINE_EXTERNAL_LIBRARIES
        -static-libgcc
        -static-libstdc++
)

# 靜態 .a 只會解它後面還沒解掉的符號。gnu ld 單趟，pthread／dl 若排在 libcrypto 前面就補不上。
# 把找到的 .a 在最後再放一次，後面接 pthread 與 dl。
if(SUNSHINE_BUILD_PORTABLE)
    list(APPEND SUNSHINE_EXTERNAL_LIBRARIES
            ${VIPLE_PORTABLE_STATIC_LIBS}
            pthread
            ${CMAKE_DL_LIBS})
endif()
