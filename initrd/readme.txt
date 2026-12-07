Welcome to Zoria OS!

This file lives in the initrd: a tar archive that the Limine bootloader
loads into memory together with the kernel. Zoria reads it through its
own VFS (virtual file system).

Try:
  ls                list this folder
  cd docs           go into a folder
  cat roadmap.txt   print a file
  disks             see your SATA disks and partitions
  ls /              see all mounted file systems
  ls /initrd/bin    programs you can run: hello, guess, primes,
                    notes, sysinfo, segfault
