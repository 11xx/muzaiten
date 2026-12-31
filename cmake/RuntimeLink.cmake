# muzaiten-runtime is a relative link to the launcher, installed beside the
# helpers. GNUInstallDirs accepts relative and absolute directories, so both ends
# are resolved against the install prefix before the link is made.
function(muzaiten_install_runtime_link)
    foreach(name IN ITEMS BINDIR LIBEXECDIR)
        set(${name} "${CMAKE_INSTALL_${name}}")
        if(NOT IS_ABSOLUTE "${${name}}")
            string(PREPEND ${name} "\${CMAKE_INSTALL_PREFIX}/")
        endif()
    endforeach()
    install(CODE "
    set(_mzt_link \"${LIBEXECDIR}/muzaiten/muzaiten-runtime\")
    file(RELATIVE_PATH _mzt_target \"${LIBEXECDIR}/muzaiten\" \"${BINDIR}/muzaiten\")
    file(MAKE_DIRECTORY \"\$ENV{DESTDIR}${LIBEXECDIR}/muzaiten\")
    file(REMOVE \"\$ENV{DESTDIR}\${_mzt_link}\")
    execute_process(
        COMMAND \"${CMAKE_COMMAND}\" -E create_symlink \"\${_mzt_target}\" \"\$ENV{DESTDIR}\${_mzt_link}\"
        RESULT_VARIABLE _mzt_rc
    )
    if(NOT _mzt_rc EQUAL 0)
        message(FATAL_ERROR \"Failed to create muzaiten-runtime symlink at \$ENV{DESTDIR}\${_mzt_link}\")
    endif()
    list(APPEND CMAKE_INSTALL_MANIFEST_FILES \"\${_mzt_link}\")
")
endfunction()
