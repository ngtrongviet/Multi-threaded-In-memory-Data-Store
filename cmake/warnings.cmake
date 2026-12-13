# Warning policy for coreshard's own targets. 
function(coreshard_enable_warnings target)
  target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
  # -Werror through CMake's target property (CMake >= 3.24). It emits exactly -Werror, and a
  # one-off local build can opt out with --compile-no-warning-as-error, without editing this file.
  set_target_properties(${target} PROPERTIES COMPILE_WARNING_AS_ERROR ON)
endfunction()
