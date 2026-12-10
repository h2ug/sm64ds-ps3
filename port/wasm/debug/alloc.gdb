set pagination off
set confirm off
handle SIGSEGV nostop noprint pass
handle SIGBUS nostop noprint pass
break w2c_sm64_Memory0x3A0x3AAllocate0x28unsigned0x20int0x29
commands
silent
set $sz1=$esi
continue
end
break w2c_sm64_Memory0x3A0x3AAllocate0x28unsigned0x20int0x2C0x20int0x29
commands
silent
set $sz2=$esi
set $al2=$edx
continue
end
break w2c_sm64_mHeap0x3A0x3AExpHeap_t0x3A0x3AVAllocate0x28unsigned0x20int0x2C0x20int0x29
commands
silent
set $vh=$esi
set $vsz=$edx
set $val=$ecx
continue
end
break w2c_sm64_OS_Terminate
commands
printf "last Allocate(size) %u (0x%x); last Allocate(size,align) %u align %d; last ExpHeap VAllocate heap 0x%x size 0x%x align %d\n", $sz1, $sz1, $sz2, $al2, $vh, $vsz, $val
bt 6
kill
quit
end
run --root build-wasm/root > /dev/null 2> /dev/null
