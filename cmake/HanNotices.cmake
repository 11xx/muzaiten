# Source and binary distributions carry the same scoped attributions and copies
# for the Han reading data compiled into libfold.
function(muzaiten_install_han_notices source_root)
    set(notice_source "${source_root}/third_party/libfold/data/tables/han")
    set(notice_destination "${CMAKE_INSTALL_DATAROOTDIR}/licenses/muzaiten")
    install(FILES "${source_root}/UNLICENSE" "${notice_source}/NOTICE"
        DESTINATION "${notice_destination}" COMPONENT HanNotices)
    install(DIRECTORY "${notice_source}/licenses"
        DESTINATION "${notice_destination}" COMPONENT HanNotices)
endfunction()
