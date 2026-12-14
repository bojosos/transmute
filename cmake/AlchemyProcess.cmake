# Darwin process model (docs/ALCHEMY_PROCESS.md): pipes, fork/vfork
# emulation, posix_spawn, exec, wait, kill, popen/system with the built-in
# shell. The proc_model fixture runs in separate Alchemy processes at the
# default and a rebased load address, on the reference engine and alchemy-fx.
if(BUILD_TESTING AND ALCHEMY_CLANG AND ALCHEMY_LD64_LLD AND macos_dir)
    alchemy_object(proc_link_system proc_link_system.c)
    alchemy_object(proc_model proc_model.c)
    add_custom_command(OUTPUT "${macos_dir}/proc_link_system.dylib"
        COMMAND "${ALCHEMY_LD64_LLD}" ${macos_link_options} -dylib
            -install_name /usr/lib/libSystem.B.dylib "${macos_dir}/proc_link_system.o"
            -o "${macos_dir}/proc_link_system.dylib"
        DEPENDS "${macos_dir}/proc_link_system.o" VERBATIM)
    add_custom_command(OUTPUT "${macos_dir}/proc_model"
        COMMAND "${ALCHEMY_LD64_LLD}" ${macos_link_options} -e _main
            "${macos_dir}/proc_model.o" "${macos_dir}/proc_link_system.dylib" -o "${macos_dir}/proc_model"
        DEPENDS "${macos_dir}/proc_model.o" "${macos_dir}/proc_link_system.dylib" VERBATIM)
    set(process_fixtures "${macos_dir}/proc_model")
    if(TARGET alchemy-fx)
        # Selection happens before main and depends on all imported symbols.
        # Build separate executables for the dlsym and forkpty cases.
        foreach(variant IN ITEMS lookup pty)
            string(TOUPPER "${variant}" fork_define)
            set(fork_image "${macos_dir}/proc_model_${variant}")
            add_custom_command(OUTPUT "${fork_image}" BYPRODUCTS "${fork_image}.o"
                COMMAND "${ALCHEMY_CLANG}" --target=arm64-apple-macos11
                    -ffreestanding -fno-builtin -fno-stack-protector -O1 -c "-DPROC_MODEL_${fork_define}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/macos/proc_model.c" -o "${fork_image}.o"
                COMMAND "${ALCHEMY_LD64_LLD}" ${macos_link_options} -e _main
                    "${fork_image}.o" "${macos_dir}/proc_link_system.dylib" -o "${fork_image}"
                DEPENDS tests/fixtures/macos/proc_model.c "${macos_dir}/proc_link_system.dylib" VERBATIM)
            list(APPEND process_fixtures "${fork_image}")
        endforeach()
    endif()
    add_custom_target(alchemy_process_fixtures DEPENDS ${process_fixtures})
    add_executable(alchemy_process_model_tests tests/alchemy_process_model_tests.cpp)
    add_dependencies(alchemy_process_model_tests alchemy_process_fixtures alchemy)
    # The reference engine runs every thread on its own stack: no fork emulation
    # (fork fails with ENOSYS, which the violation case also expects).
    add_test(NAME alchemy_process_model COMMAND alchemy_process_model_tests "$<TARGET_FILE:alchemy>" "${macos_dir}/proc_model"
        pipe spawn wait popen cloexec kill violation shell interactive installer exec)
    set_tests_properties(alchemy_process_model PROPERTIES TIMEOUT 900 ENVIRONMENT "ALCHEMY_FORK_MODE=worker")
    # Descriptors 3 and up handed to the root guest process (alchemy --fd):
    # inherited anonymous pipes, named pipes and files, modes, close and EOF.
    alchemy_object(root_fds root_fds.c)
    add_custom_command(OUTPUT "${macos_dir}/root_fds"
        COMMAND "${ALCHEMY_LD64_LLD}" ${macos_link_options} -e _main
            "${macos_dir}/root_fds.o" "${macos_dir}/proc_link_system.dylib" -o "${macos_dir}/root_fds"
        DEPENDS "${macos_dir}/root_fds.o" "${macos_dir}/proc_link_system.dylib" VERBATIM)
    add_custom_target(alchemy_root_fds_fixture DEPENDS "${macos_dir}/root_fds")
    add_executable(alchemy_root_descriptor_tests tests/alchemy_root_descriptor_tests.cpp)
    add_dependencies(alchemy_root_descriptor_tests alchemy_root_fds_fixture alchemy)
    add_test(NAME alchemy_process_root_fds COMMAND alchemy_root_descriptor_tests "$<TARGET_FILE:alchemy>" "${macos_dir}/root_fds")
    set_tests_properties(alchemy_process_root_fds PROPERTIES TIMEOUT 600)
    if(TARGET alchemy-fx)
        add_dependencies(alchemy_process_model_tests alchemy-fx)
        set(fork_ui "ALCHEMY_GUI_CLOAK=1;ALCHEMY_GUI_NO_ACTIVATE=1;ALCHEMY_GUI_NO_CRASH_DIALOG=1")
        add_test(NAME alchemy_process_model_fx COMMAND alchemy_process_model_tests "$<TARGET_FILE:alchemy-fx>" "${macos_dir}/proc_model")
        # The violation case expects the worker's pre-exec call guard.
        set_tests_properties(alchemy_process_model_fx PROPERTIES TIMEOUT 900
            ENVIRONMENT "ALCHEMY_FORK_MODE=worker;${fork_ui}")
        # The driver runs both load addresses, counts actual host processes,
        # and requires a single constructor invocation across parent and child.
        add_test(NAME alchemy_fork_process_fx COMMAND alchemy_process_model_tests "$<TARGET_FILE:alchemy-fx>"
            "${macos_dir}/proc_model" forkprocess forktls boost forkjoinedprocess)
        add_test(NAME alchemy_fork_private_map_fx COMMAND alchemy_process_model_tests "$<TARGET_FILE:alchemy-fx>"
            "${macos_dir}/proc_model" forkmap forkcallback forklimit)
        set_tests_properties(alchemy_fork_process_fx alchemy_fork_private_map_fx PROPERTIES TIMEOUT 120
            ENVIRONMENT "ALCHEMY_FORK_MODE=process;${fork_ui}")
        # An eligible CLI must run an independent child even without mappings.
        # A refused snapshot must not fall through to a synchronous worker.
        add_test(NAME alchemy_fork_auto_fx COMMAND alchemy_process_model_tests "$<TARGET_FILE:alchemy-fx>"
            "${macos_dir}/proc_model" forkprocess forkmap forkcallback forklimit forkjoinedauto)
        add_test(NAME alchemy_fork_auto_lookup_fx COMMAND alchemy_process_model_tests "$<TARGET_FILE:alchemy-fx>"
            "${macos_dir}/proc_model_lookup" forkprocess)
        set_tests_properties(alchemy_fork_auto_fx alchemy_fork_auto_lookup_fx PROPERTIES TIMEOUT 240
            ENVIRONMENT "ALCHEMY_FORK_MODE=auto;${fork_ui}")
        add_test(NAME alchemy_fork_default_fx COMMAND alchemy_process_model_tests "$<TARGET_FILE:alchemy-fx>"
            "${macos_dir}/proc_model" forkprocess forkmap forkcallback forkjoined)
        add_test(NAME alchemy_fork_default_lookup_fx COMMAND alchemy_process_model_tests "$<TARGET_FILE:alchemy-fx>"
            "${macos_dir}/proc_model_lookup" childexit violation)
        add_test(NAME alchemy_fork_default_pty_fx COMMAND alchemy_process_model_tests "$<TARGET_FILE:alchemy-fx>"
            "${macos_dir}/proc_model_pty" forkpty)
        set_tests_properties(alchemy_fork_default_fx alchemy_fork_default_lookup_fx alchemy_fork_default_pty_fx
            PROPERTIES TIMEOUT 240 ENVIRONMENT "${fork_ui}" ENVIRONMENT_MODIFICATION "ALCHEMY_FORK_MODE=unset:")
        add_test(NAME alchemy_fork_empty_fx COMMAND alchemy_process_model_tests "$<TARGET_FILE:alchemy-fx>"
            "${macos_dir}/proc_model" --empty-fork-mode violation)
        add_test(NAME alchemy_fork_unknown_fx COMMAND alchemy_process_model_tests "$<TARGET_FILE:alchemy-fx>"
            "${macos_dir}/proc_model" violation)
        set_tests_properties(alchemy_fork_empty_fx alchemy_fork_unknown_fx PROPERTIES TIMEOUT 120
            ENVIRONMENT "ALCHEMY_FORK_MODE=unknown;${fork_ui}")
        add_dependencies(alchemy_root_descriptor_tests alchemy-fx)
        add_test(NAME alchemy_process_root_fds_fx COMMAND alchemy_root_descriptor_tests "$<TARGET_FILE:alchemy-fx>" "${macos_dir}/root_fds")
        set_tests_properties(alchemy_process_root_fds_fx PROPERTIES TIMEOUT 600 ENVIRONMENT "ALCHEMY_GUI_NO_ACTIVATE=1")
        # Cross-process shared memory (mmap MAP_SHARED, shm_open, ulock and
        # process-shared pthread objects): two alchemy-fx processes, a parent
        # and its posix_spawn'd child, share a segment and synchronize.
        alchemy_object(shm_link_system shm_link_system.c)
        alchemy_object(shm_model shm_model.c)
        add_custom_command(OUTPUT "${macos_dir}/shm_link_system.dylib"
            COMMAND "${ALCHEMY_LD64_LLD}" ${macos_link_options} -dylib
                -install_name /usr/lib/libSystem.B.dylib "${macos_dir}/shm_link_system.o"
                -o "${macos_dir}/shm_link_system.dylib"
            DEPENDS "${macos_dir}/shm_link_system.o" VERBATIM)
        add_custom_command(OUTPUT "${macos_dir}/shm_model"
            COMMAND "${ALCHEMY_LD64_LLD}" ${macos_link_options} -e _main
                "${macos_dir}/shm_model.o" "${macos_dir}/shm_link_system.dylib" -o "${macos_dir}/shm_model"
            DEPENDS "${macos_dir}/shm_model.o" "${macos_dir}/shm_link_system.dylib" VERBATIM)
        add_custom_target(alchemy_shm_fixtures DEPENDS "${macos_dir}/shm_model")
        add_dependencies(alchemy_process_model_tests alchemy_shm_fixtures)
        add_test(NAME alchemy_shared_memory_fx COMMAND alchemy_process_model_tests "$<TARGET_FILE:alchemy-fx>" "${macos_dir}/shm_model"
            filemap shm ulock pmutex)
        set_tests_properties(alchemy_shared_memory_fx PROPERTIES TIMEOUT 900 ENVIRONMENT "ALCHEMY_GUI_NO_ACTIVATE=1")
        # Chrome support, libSystem process level (c2): pids across processes,
        # proc_pidinfo/sysctl of other processes, dispatch PROC exit of a
        # non-child, fcntl/flock locks between processes, devfs nodes.
        alchemy_object(process_tree_system process_tree_system.c)
        alchemy_object(process_tree process_tree.c)
        add_custom_command(OUTPUT "${macos_dir}/process_tree_system.dylib"
            COMMAND "${ALCHEMY_LD64_LLD}" ${macos_link_options} -dylib
                -install_name /usr/lib/libSystem.B.dylib "${macos_dir}/process_tree_system.o"
                -o "${macos_dir}/process_tree_system.dylib"
            DEPENDS "${macos_dir}/process_tree_system.o" VERBATIM)
        add_custom_command(OUTPUT "${macos_dir}/process_tree"
            COMMAND "${ALCHEMY_LD64_LLD}" ${macos_link_options} -e _main
                "${macos_dir}/process_tree.o" "${macos_dir}/process_tree_system.dylib" -o "${macos_dir}/process_tree"
            DEPENDS "${macos_dir}/process_tree.o" "${macos_dir}/process_tree_system.dylib" VERBATIM)
        add_custom_target(alchemy_process_tree_fixtures DEPENDS "${macos_dir}/process_tree")
        add_dependencies(alchemy_process_model_tests alchemy_process_tree_fixtures)
        add_test(NAME alchemy_process_tree_fx COMMAND alchemy_process_model_tests "$<TARGET_FILE:alchemy-fx>" "${macos_dir}/process_tree"
            identity watch locks dev launchctl)
        set_tests_properties(alchemy_process_tree_fx PROPERTIES TIMEOUT 900 ENVIRONMENT "ALCHEMY_GUI_NO_ACTIVATE=1;ALCHEMY_NETWORK=loopback")
        # The executable's load range is held from process start (rebased runs
        # used to fail intermittently under load): the regression check, then
        # the rebased cases from 6 drivers at once.
        add_test(NAME alchemy_process_tree_fx_rebased COMMAND alchemy_process_model_tests "$<TARGET_FILE:alchemy-fx>" "${macos_dir}/process_tree"
            --hold-check --loop=3,6 identity dev launchctl)
        set_tests_properties(alchemy_process_tree_fx_rebased PROPERTIES TIMEOUT 900 ENVIRONMENT "ALCHEMY_GUI_NO_ACTIVATE=1;ALCHEMY_NETWORK=loopback")
    endif()
endif()
