#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/capability.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

static int trusted_regular_or_dir(const char *path, int expect_dir) {
  struct stat st;
  if (lstat(path, &st) != 0 || S_ISLNK(st.st_mode) || st.st_uid != 0 ||
      (st.st_mode & 022) != 0)
    return 0;
  return expect_dir ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode);
}

static int wants_art_preload(int argc, char **argv) {
  int has_art_role = 0;
  for (int i = 1; i < argc; ++i) {
    const char *a = argv[i];
    if (!strcmp(a, "--session") || !strcmp(a, "--broker") ||
        !strcmp(a, "--status") || !strcmp(a, "--is-running") ||
        !strcmp(a, "--close") || !strcmp(a, "--dump-threads") ||
        !strcmp(a, "--print-limits") || !strcmp(a, "--aot-idle"))
      return 0;
    if (!strcmp(a, "--package") || !strcmp(a, "--manager") ||
        !strcmp(a, "--zygote"))
      has_art_role = 1;
  }
  return has_art_role;
}

static int wants_android_mount_ns(int argc, char **argv) {
  int has_role = 0;
  for (int i = 1; i < argc; ++i) {
    const char *a = argv[i];
    if (!strcmp(a, "--broker") || !strcmp(a, "--status") ||
        !strcmp(a, "--is-running") || !strcmp(a, "--close") ||
        !strcmp(a, "--dump-threads") || !strcmp(a, "--print-limits") ||
        !strcmp(a, "--aot-idle"))
      return 0;
    if (!strcmp(a, "--session") || !strcmp(a, "--package") ||
        !strcmp(a, "--manager") || !strcmp(a, "--zygote"))
      has_role = 1;
  }
  return has_role;
}

static int needs_non_halium_android_ns(void) {
  struct stat st;
  if (stat("/system", &st) != 0 || !S_ISDIR(st.st_mode))
    return 1;
  if (lstat("/dev/binder", &st) == 0 && !S_ISCHR(st.st_mode))
    return 1;
  return 0;
}

static unsigned long vfs_to_mount_flags(const char *path) {
  struct statvfs vfs;
  if (statvfs(path, &vfs) != 0)
    return 0;
  unsigned long out = 0;
  if (vfs.f_flag & ST_NOSUID)
    out |= MS_NOSUID;
  if (vfs.f_flag & ST_NODEV)
    out |= MS_NODEV;
  if (vfs.f_flag & ST_NOEXEC)
    out |= MS_NOEXEC;
  if (vfs.f_flag & ST_NOATIME)
    out |= MS_NOATIME;
  if (vfs.f_flag & ST_NODIRATIME)
    out |= MS_NODIRATIME;
  if (vfs.f_flag & ST_RELATIME)
    out |= MS_RELATIME;
  return out;
}

static void chown_root(const char *path) {
  if (lchown(path, 0, 0) != 0) {}
}

static int bind_mount_ro(const char *src, const char *dst, int is_dir) {
  if (is_dir) {
    if (mkdir(dst, 0755) != 0 && errno != EEXIST)
      return -1;
    chown_root(dst);
  } else {
    int fd = open(dst, O_CREAT | O_WRONLY | O_CLOEXEC, 0444);
    if (fd < 0)
      return -1;
    close(fd);
    chown_root(dst);
  }
  if (mount(src, dst, NULL, MS_BIND, NULL) != 0)
    return -1;
  unsigned long extra = vfs_to_mount_flags(src);
  (void)mount(NULL, dst, NULL, MS_BIND | MS_REMOUNT | MS_RDONLY | extra, NULL);
  return 0;
}

static void add_system_bin_symlink(const char *sys_bin, const char *name, const char *target) {
  char dst[PATH_MAX];
  struct stat st;
  if (snprintf(dst, sizeof(dst), "%s/%s", sys_bin, name) >= (int)sizeof(dst))
    return;
  if (lstat(dst, &st) == 0)
    return;
  if (symlink(target, dst) == 0)
    chown_root(dst);
}

static void populate_system_bin(const char *mntroot, const char *root) {
  char sys_bin[PATH_MAX], root_bin[PATH_MAX];
  if (snprintf(sys_bin, sizeof(sys_bin), "%s/system/bin", mntroot) >= (int)sizeof(sys_bin) ||
      mkdir(sys_bin, 0755) != 0)
    return;
  chown_root(sys_bin);

  /* Ensure /system/bin/sh resolves to the host POSIX shell so bionic popen() works. */
  struct stat st;
  if (stat("/bin/sh", &st) == 0)
    add_system_bin_symlink(sys_bin, "sh", "/bin/sh");
  else if (stat("/usr/bin/sh", &st) == 0)
    add_system_bin_symlink(sys_bin, "sh", "/usr/bin/sh");

  /* Symlink SailDroid tools (e.g. getprop, dalvikvm) back to <root>/bin/<name>
   * so /proc/self/exe canonicalizes inside the verified component tree. */
  if (snprintf(root_bin, sizeof(root_bin), "%s/bin", root) < (int)sizeof(root_bin) &&
      trusted_regular_or_dir(root_bin, 1)) {
    DIR *bd = opendir(root_bin);
    if (bd) {
      struct dirent *e;
      while ((e = readdir(bd)) != NULL) {
        if (e->d_name[0] == '.')
          continue;
        char target[PATH_MAX];
        if (snprintf(target, sizeof(target), "%s/%s", root_bin, e->d_name) < (int)sizeof(target))
          add_system_bin_symlink(sys_bin, e->d_name, target);
      }
      closedir(bd);
    }
  }

  /* Expose standard POSIX shell utilities under /system/bin as on Android. */
  static const char *const kTools[] = {
      "ls", "cat", "id", "uname", "ps", "stat", "grep", "sed", "awk", "tr",
      "cut", "head", "tail", "wc", "df", "mount", "env", "which", "echo",
      "test", "[", "true", "false", "sleep", "rm", "cp", "mv", "mkdir",
      "chmod", "readlink", "dirname", "basename", "realpath", "date", "pwd",
      "printenv", "whoami", "find", "xargs", "sort", "uniq", "tee", "dd",
      "kill", "expr", "seq", "mktemp", "ping", "ip", "ifconfig", "netstat",
  };
  for (size_t i = 0; i < sizeof(kTools) / sizeof(kTools[0]); ++i) {
    char cand[PATH_MAX];
    if (snprintf(cand, sizeof(cand), "/bin/%s", kTools[i]) < (int)sizeof(cand) &&
        stat(cand, &st) == 0) {
      add_system_bin_symlink(sys_bin, kTools[i], cand);
    } else if (snprintf(cand, sizeof(cand), "/usr/bin/%s", kTools[i]) < (int)sizeof(cand) &&
               stat(cand, &st) == 0) {
      add_system_bin_symlink(sys_bin, kTools[i], cand);
    }
  }
}

static void populate_system_framework(const char *mntroot, const char *root) {
  char sys_fw[PATH_MAX], root_fw[PATH_MAX];
  if (snprintf(sys_fw, sizeof(sys_fw), "%s/system/framework", mntroot) >= (int)sizeof(sys_fw) ||
      mkdir(sys_fw, 0755) != 0)
    return;
  chown_root(sys_fw);

  if (snprintf(root_fw, sizeof(root_fw), "%s/system/framework", root) < (int)sizeof(root_fw) &&
      trusted_regular_or_dir(root_fw, 1)) {
    DIR *fd = opendir(root_fw);
    if (fd) {
      struct dirent *e;
      while ((e = readdir(fd)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
          continue;
        char s[PATH_MAX], d[PATH_MAX];
        struct stat st;
        if (snprintf(s, sizeof(s), "%s/%s", root_fw, e->d_name) >= (int)sizeof(s) ||
            snprintf(d, sizeof(d), "%s/%s", sys_fw, e->d_name) >= (int)sizeof(d))
          continue;
        if (lstat(s, &st) != 0 || S_ISLNK(st.st_mode))
          continue;
        if (S_ISDIR(st.st_mode) || S_ISREG(st.st_mode))
          (void)bind_mount_ro(s, d, S_ISDIR(st.st_mode) ? 1 : 0);
      }
      closedir(fd);
    }
  }

  static const struct {
    const char *src_rel;
    const char *dst_name;
  } kFrameworkJars[] = {
      {"java/dex/art/framework28-classes.jar", "framework.jar"},
      {"java/dex/art/core-oj.jar", "core-oj.jar"},
      {"java/dex/art/core-libart.jar", "core-libart.jar"},
      {"java/dex/art/bouncycastle-hostdex.jar", "bouncycastle.jar"},
      {"java/dex/art/apache-xml-hostdex.jar", "apache-xml.jar"},
      {"java/dex/art/core-junit-hostdex.jar", "core-junit.jar"},
  };
  for (size_t i = 0; i < sizeof(kFrameworkJars) / sizeof(kFrameworkJars[0]); ++i) {
    char s[PATH_MAX], d[PATH_MAX];
    struct stat st;
    if (snprintf(s, sizeof(s), "%s/%s", root, kFrameworkJars[i].src_rel) >= (int)sizeof(s) ||
        snprintf(d, sizeof(d), "%s/%s", sys_fw, kFrameworkJars[i].dst_name) >= (int)sizeof(d))
      continue;
    if (lstat(d, &st) == 0)
      continue;
    if (trusted_regular_or_dir(s, 0))
      (void)bind_mount_ro(s, d, 0);
  }
}

static int is_essential_root_dir(const char *name) {
  return !strcmp(name, "dev") || !strcmp(name, "proc") || !strcmp(name, "sys") ||
         !strcmp(name, "opt") || !strcmp(name, "home") || !strcmp(name, "usr") ||
         !strcmp(name, "lib") || !strcmp(name, "lib64") || !strcmp(name, "etc") ||
         !strcmp(name, "run") || !strcmp(name, "tmp") || !strcmp(name, "var") ||
         !strcmp(name, "bin");
}

/* On non-Halium Linux hosts (e.g. pure Mesa/binderfs devices where host /system
 * is absent and /dev/binder is a 0-byte placeholder), establish a per-process
 * private Linux mount namespace exposing the standard Android 9 root layout
 * (/system, /vendor, /dev/binder, /dev/hwbinder, /sdcard, /storage/emulated/0)
 * backed strictly by SailDroid's root-owned release tree and private binderfs
 * nodes. Never touches host mounts or host OS files, and is a no-op on Halium
 * hosts where /system and /dev/binder already exist. */
static void setup_non_halium_android_namespace(const char *root) {
  if (!root || root[0] != '/' || !trusted_regular_or_dir(root, 1))
    return;
  char mntroot[PATH_MAX];
  if (snprintf(mntroot, sizeof(mntroot), "%s/mntroot", root) >= (int)sizeof(mntroot) ||
      !trusted_regular_or_dir(mntroot, 1))
    return;

  char top_component[NAME_MAX + 1];
  const char *after_slash = root + 1;
  const char *next_slash = strchr(after_slash, '/');
  size_t top_len = next_slash ? (size_t)(next_slash - after_slash) : strlen(after_slash);
  if (top_len == 0 || top_len >= sizeof(top_component))
    return;
  memcpy(top_component, after_slash, top_len);
  top_component[top_len] = '\0';

  if (unshare(CLONE_NEWNS) != 0) {
    fprintf(stderr, "SDHOST=android_mount_ns|status=skipped|step=unshare|errno=%d\n", errno);
    return;
  }
  if (mount(NULL, "/", NULL, MS_REC | MS_SLAVE, NULL) != 0) {
    fprintf(stderr, "SDHOST=android_mount_ns|status=skipped|step=rslave|errno=%d\n", errno);
    return;
  }
  if (mount("tmpfs", mntroot, "tmpfs", MS_NOSUID | MS_NODEV, "size=8m,mode=0755,uid=0,gid=0") != 0) {
    fprintf(stderr, "SDHOST=android_mount_ns|status=skipped|step=tmpfs|errno=%d\n", errno);
    return;
  }

  mode_t saved_umask = umask(0022);
  DIR *dir = opendir("/");
  if (!dir) {
    umask(saved_umask);
    (void)umount2(mntroot, MNT_DETACH);
    return;
  }
  int host_has_system = 0, host_has_vendor = 0, host_has_sdcard = 0, host_has_storage = 0;
  int failed = 0;
  struct dirent *ent;
  while ((ent = readdir(dir)) != NULL) {
    const char *name = ent->d_name;
    if (!strcmp(name, ".") || !strcmp(name, ".."))
      continue;
    if (!strcmp(name, "system")) host_has_system = 1;
    else if (!strcmp(name, "vendor")) host_has_vendor = 1;
    else if (!strcmp(name, "sdcard")) host_has_sdcard = 1;
    else if (!strcmp(name, "storage")) host_has_storage = 1;

    char src[PATH_MAX], dst[PATH_MAX];
    if (snprintf(src, sizeof(src), "/%s", name) >= (int)sizeof(src) ||
        snprintf(dst, sizeof(dst), "%s/%s", mntroot, name) >= (int)sizeof(dst)) {
      continue;
    }
    struct stat st;
    if (lstat(src, &st) != 0)
      continue;
    if (S_ISLNK(st.st_mode)) {
      char linkbuf[PATH_MAX];
      ssize_t n = readlink(src, linkbuf, sizeof(linkbuf) - 1);
      if (n > 0 && n < (ssize_t)sizeof(linkbuf)) {
        linkbuf[n] = '\0';
        if (symlink(linkbuf, dst) == 0)
          chown_root(dst);
      }
    } else if (S_ISDIR(st.st_mode)) {
      mode_t mode = (st.st_mode & 07777) ? (st.st_mode & 07777) : 0755;
      if (mkdir(dst, mode) != 0 && errno != EEXIST) {
        if (is_essential_root_dir(name)) {
          failed = 1;
          break;
        }
        continue;
      }
      unsigned long mflags = !strcmp(name, top_component) ? MS_BIND : (MS_BIND | MS_REC);
      if (mount(src, dst, NULL, mflags, NULL) != 0) {
        if (is_essential_root_dir(name)) {
          failed = 1;
          break;
        }
      }
    } else if (S_ISREG(st.st_mode)) {
      int fd = open(dst, O_CREAT | O_WRONLY | O_CLOEXEC, st.st_mode & 0777);
      if (fd >= 0) {
        close(fd);
        (void)mount(src, dst, NULL, MS_BIND, NULL);
      }
    }
  }
  closedir(dir);
  if (failed) {
    umask(saved_umask);
    fprintf(stderr, "SDHOST=android_mount_ns|status=skipped|step=replicate|errno=%d\n", errno);
    (void)umount2(mntroot, MNT_DETACH);
    return;
  }

  /* Isolate /dev inside our private namespace before bind-mounting private
   * binderfs nodes so nothing can ever propagate back to host /dev. */
  int binder_bound = 0, hwbinder_bound = 0;
  char dev_dir[PATH_MAX];
  if (snprintf(dev_dir, sizeof(dev_dir), "%s/dev", mntroot) < (int)sizeof(dev_dir) &&
      mount(NULL, dev_dir, NULL, MS_REC | MS_PRIVATE, NULL) == 0) {
    static const struct {
      const char *dev_name;
      const char *priv_path;
    } kBinderNodes[] = {
        {"binder", "/home/art/runtime/binder/binder"},
        {"hwbinder", "/home/art/runtime/binder/hwbinder"},
        {"vndbinder", "/home/art/runtime/binder/vndbinder"},
    };
    for (size_t i = 0; i < sizeof(kBinderNodes) / sizeof(kBinderNodes[0]); ++i) {
      struct stat pst, dst_st;
      char dst_dev[PATH_MAX];
      if (lstat(kBinderNodes[i].priv_path, &pst) != 0 || !S_ISCHR(pst.st_mode))
        continue;
      if (snprintf(dst_dev, sizeof(dst_dev), "%s/dev/%s", mntroot,
                   kBinderNodes[i].dev_name) >= (int)sizeof(dst_dev))
        continue;
      if (lstat(dst_dev, &dst_st) == 0 && !S_ISCHR(dst_st.st_mode)) {
        if (mount(kBinderNodes[i].priv_path, dst_dev, NULL, MS_BIND, NULL) == 0) {
          if (i == 0) binder_bound = 1;
          else if (i == 1) hwbinder_bound = 1;
        }
      }
    }
  }

  /* Match Android 9 DAC/SELinux policy for /proc/cmdline inside our private
   * mount namespace: on non-Halium Linux kernels /proc/cmdline is 0444 and
   * exposes host boot parameters, whereas Android 9 returns EACCES to
   * untrusted apps. Isolate /proc first so nothing propagates to the host. */
  int cmdline_restricted = 0;
  char proc_dir[PATH_MAX], cmdline_dst[PATH_MAX];
  const char *cmdline_src = "/opt/saildroid/device-props/cmdline.restricted";
  if (trusted_regular_or_dir(cmdline_src, 0) &&
      snprintf(proc_dir, sizeof(proc_dir), "%s/proc", mntroot) < (int)sizeof(proc_dir) &&
      snprintf(cmdline_dst, sizeof(cmdline_dst), "%s/proc/cmdline", mntroot) < (int)sizeof(cmdline_dst) &&
      mount(NULL, proc_dir, NULL, MS_REC | MS_PRIVATE, NULL) == 0) {
    struct stat cst;
    if (lstat(cmdline_dst, &cst) == 0 && S_ISREG(cst.st_mode) &&
        mount(cmdline_src, cmdline_dst, NULL, MS_BIND, NULL) == 0) {
      (void)mount(NULL, cmdline_dst, NULL,
                  MS_REMOUNT | MS_BIND | MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL);
      cmdline_restricted = 1;
    }
  }

  int system_mounted = 0, vendor_mounted = 0;
  if (!host_has_system) {
    char sys_dir[PATH_MAX];
    if (snprintf(sys_dir, sizeof(sys_dir), "%s/system", mntroot) < (int)sizeof(sys_dir) &&
        mkdir(sys_dir, 0755) == 0) {
      chown_root(sys_dir);
      static const struct {
        const char *rel_src;
        const char *sub_dst;
      } kSystemDirs[] = {
          {"system/etc", "etc"},
          {"system/fonts", "fonts"},
          {"system/usr", "usr"},
          {"android-libs", "lib64"},
      };
      for (size_t i = 0; i < sizeof(kSystemDirs) / sizeof(kSystemDirs[0]); ++i) {
        char s[PATH_MAX], d[PATH_MAX];
        if (snprintf(s, sizeof(s), "%s/%s", root, kSystemDirs[i].rel_src) < (int)sizeof(s) &&
            snprintf(d, sizeof(d), "%s/system/%s", mntroot, kSystemDirs[i].sub_dst) < (int)sizeof(d) &&
            trusted_regular_or_dir(s, 1)) {
          (void)bind_mount_ro(s, d, 1);
        }
      }
      populate_system_bin(mntroot, root);
      populate_system_framework(mntroot, root);
      char prop_dst[PATH_MAX], fallback_prop[PATH_MAX];
      const char *sys_prop_src = "/opt/saildroid/device-props/system-build.prop";
      if (!trusted_regular_or_dir(sys_prop_src, 0)) {
        if (snprintf(fallback_prop, sizeof(fallback_prop), "%s/build.prop", root) < (int)sizeof(fallback_prop) &&
            trusted_regular_or_dir(fallback_prop, 0))
          sys_prop_src = fallback_prop;
        else
          sys_prop_src = NULL;
      }
      if (sys_prop_src &&
          snprintf(prop_dst, sizeof(prop_dst), "%s/system/build.prop", mntroot) < (int)sizeof(prop_dst)) {
        (void)bind_mount_ro(sys_prop_src, prop_dst, 0);
      }
      system_mounted = 1;
    }
  }

  if (!host_has_vendor) {
    char ven_dir[PATH_MAX], prop_dst[PATH_MAX], fallback_prop[PATH_MAX];
    if (snprintf(ven_dir, sizeof(ven_dir), "%s/vendor", mntroot) < (int)sizeof(ven_dir) &&
        mkdir(ven_dir, 0755) == 0) {
      chown_root(ven_dir);
      const char *ven_prop_src = "/opt/saildroid/device-props/vendor-build.prop";
      if (!trusted_regular_or_dir(ven_prop_src, 0)) {
        if (snprintf(fallback_prop, sizeof(fallback_prop), "%s/build.prop", root) < (int)sizeof(fallback_prop) &&
            trusted_regular_or_dir(fallback_prop, 0))
          ven_prop_src = fallback_prop;
        else
          ven_prop_src = NULL;
      }
      if (ven_prop_src &&
          snprintf(prop_dst, sizeof(prop_dst), "%s/vendor/build.prop", mntroot) < (int)sizeof(prop_dst)) {
        (void)bind_mount_ro(ven_prop_src, prop_dst, 0);
      }
      vendor_mounted = 1;
    }
  }

  struct stat shared_st;
  if (lstat("/home/art/data/shared", &shared_st) == 0 && S_ISDIR(shared_st.st_mode)) {
    char dst[PATH_MAX];
    if (!host_has_sdcard &&
        snprintf(dst, sizeof(dst), "%s/sdcard", mntroot) < (int)sizeof(dst)) {
      if (symlink("/home/art/data/shared", dst) == 0)
        chown_root(dst);
    }
    if (!host_has_storage &&
        snprintf(dst, sizeof(dst), "%s/storage", mntroot) < (int)sizeof(dst) &&
        mkdir(dst, 0755) == 0) {
      chown_root(dst);
      char emu[PATH_MAX], zero[PATH_MAX];
      if (snprintf(emu, sizeof(emu), "%s/storage/emulated", mntroot) < (int)sizeof(emu) &&
          mkdir(emu, 0755) == 0) {
        chown_root(emu);
        if (snprintf(zero, sizeof(zero), "%s/storage/emulated/0", mntroot) < (int)sizeof(zero) &&
            mkdir(zero, 0755) == 0) {
          chown_root(zero);
          (void)mount("/home/art/data/shared", zero, NULL, MS_BIND, NULL);
        }
      }
    }
  }

  if (chdir(mntroot) != 0 || syscall(SYS_pivot_root, ".", ".") != 0) {
    int saved = errno;
    umask(saved_umask);
    if (chdir("/") != 0) {}
    (void)umount2(mntroot, MNT_DETACH);
    fprintf(stderr, "SDHOST=android_mount_ns|status=skipped|step=pivot_root|errno=%d\n", saved);
    return;
  }
  umask(saved_umask);
  (void)umount2(".", MNT_DETACH);
  if (chdir("/") != 0) {}
  int root_ro = (mount(NULL, "/", NULL, MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV, NULL) == 0);
  fprintf(stderr,
          "SDHOST=android_mount_ns|status=active|system=%d|vendor=%d|binder=%d|hwbinder=%d|cmdline=%d|ro=%d\n",
          system_mounted, vendor_mounted, binder_bound, hwbinder_bound, cmdline_restricted, root_ro);
}

static void prepare_art_preload(const char *root) {
  if (!trusted_regular_or_dir(root, 1))
    return;
  char tex[PATH_MAX], compat[PATH_MAX], dl_bio[PATH_MAX];
  char linker_config[PATH_MAX];
  char pth_bio[PATH_MAX], math_so[PATH_MAX], icu_so[PATH_MAX], lib_path[PATH_MAX * 2];
  if (snprintf(linker_config, sizeof(linker_config), "%s/linker-config", root) >= (int)sizeof(linker_config) ||
      !trusted_regular_or_dir(linker_config, 1))
    return;
  if (snprintf(tex, sizeof(tex), "%s/lib/libsdtexture-host.so", root) >= (int)sizeof(tex) ||
      snprintf(compat, sizeof(compat), "%s/lib/libsdcompat.so", root) >= (int)sizeof(compat))
    return;
  if (!trusted_regular_or_dir(tex, 0) || !trusted_regular_or_dir(compat, 0))
    return;
  int dl_ok = 0;
  char linker_dir[PATH_MAX];
  if (snprintf(linker_dir, sizeof(linker_dir), "%s/lib/linker", root) < (int)sizeof(linker_dir) &&
      snprintf(dl_bio, sizeof(dl_bio), "%s/libdl_bio.so.0", linker_dir) < (int)sizeof(dl_bio) &&
      trusted_regular_or_dir(linker_dir, 1) && trusted_regular_or_dir(dl_bio, 0)) {
    dl_ok = 1;
  } else if (snprintf(dl_bio, sizeof(dl_bio), "%s/lib/libdl_bio.so.0", root) < (int)sizeof(dl_bio) &&
             trusted_regular_or_dir(dl_bio, 0)) {
    dl_ok = 1;
  }
  if (!dl_ok)
    return;

  char preload[PATH_MAX * 6];
  size_t used = (size_t)snprintf(preload, sizeof(preload), "%s:%s:", tex, compat);
  if (used >= sizeof(preload))
    return;

  if (snprintf(pth_bio, sizeof(pth_bio), "%s/lib/libpthread_bio.so.0", root) < (int)sizeof(pth_bio) &&
      trusted_regular_or_dir(pth_bio, 0)) {
    used += (size_t)snprintf(preload + used, sizeof(preload) - used, "%s:", pth_bio);
    if (used >= sizeof(preload))
      return;
  }
  if (snprintf(math_so, sizeof(math_so), "%s/lib/libsdstrictmath-fdlibm.so", root) < (int)sizeof(math_so) &&
      trusted_regular_or_dir(math_so, 0)) {
    used += (size_t)snprintf(preload + used, sizeof(preload) - used, "%s:", math_so);
    if (used >= sizeof(preload))
      return;
  }
  if (snprintf(icu_so, sizeof(icu_so), "%s/lib/libsdcharacter-icu63.so", root) < (int)sizeof(icu_so) &&
      trusted_regular_or_dir(icu_so, 0)) {
    used += (size_t)snprintf(preload + used, sizeof(preload) - used, "%s:", icu_so);
    if (used >= sizeof(preload))
      return;
  }
  used += (size_t)snprintf(preload + used, sizeof(preload) - used, "%s:libresolv.so.2", dl_bio);
  if (used >= sizeof(preload))
    return;

  if (snprintf(lib_path, sizeof(lib_path), "%s/lib:/home/art/lib", root) < (int)sizeof(lib_path))
    setenv("LD_LIBRARY_PATH", lib_path, 1);
  /* The Bionic loader reads its component mappings in its constructor.
   * Publish them before the exec that loads libdl_bio. */
  if (setenv("ANDROID_ROOT", root, 1) ||
      setenv("BIONIC_TRANSLATION_CONFIG_DIR", linker_config, 1) ||
      setenv("SAILDROID_STRICT_LINK", "1", 1))
    return;
  setenv("LD_PRELOAD", preload, 1);

  {
    const char *disable_malloc = getenv("SAILDROID_DISABLE_MALLOC_TUNING");
    int tune_malloc = !(disable_malloc && !strcmp(disable_malloc, "1"));
    const char *existing = getenv("GLIBC_TUNABLES");
    char combined[1024];
    size_t used_t = 0;
    combined[0] = '\0';
    if (existing && existing[0]) {
      int n = snprintf(combined, sizeof(combined), "%s", existing);
      if (n > 0 && (size_t)n < sizeof(combined))
        used_t = (size_t)n;
    }
    /* Tune glibc malloc for 100+ thread Android apps/games: cap arenas to 4
     * and pin mmap/trim thresholds at 256 KiB so glibc does not ratchet
     * mmap_threshold to 32 MiB and trap freed multi-MB buffers in per-thread
     * arenas. Respect any user-supplied GLIBC_TUNABLES overrides. */
    struct {
      const char *prefix;
      const char *kv;
      int enabled;
    } kTunables[] = {
        {"glibc.pthread.rseq=", "glibc.pthread.rseq=0", 1},
        {"glibc.malloc.arena_max=", "glibc.malloc.arena_max=4", tune_malloc},
        {"glibc.malloc.mmap_threshold=", "glibc.malloc.mmap_threshold=262144", tune_malloc},
        {"glibc.malloc.trim_threshold=", "glibc.malloc.trim_threshold=262144", tune_malloc},
    };
    for (size_t i = 0; i < sizeof(kTunables) / sizeof(kTunables[0]); ++i) {
      if (!kTunables[i].enabled || strstr(combined, kTunables[i].prefix))
        continue;
      int n = snprintf(combined + used_t, sizeof(combined) - used_t, "%s%s",
                       used_t ? ":" : "", kTunables[i].kv);
      if (n > 0 && used_t + (size_t)n < sizeof(combined))
        used_t += (size_t)n;
    }
    if (used_t > 0)
      setenv("GLIBC_TUNABLES", combined, 1);
  }
  setenv("SAILDROID_PRELOAD_ROOT", root, 1);
}

/* Only this small entry has CAP_DAC_OVERRIDE and CAP_SYS_RESOURCE. It resets
 * its inherited OOM protection and scheduling limit, then execs the unprivileged
 * native host before any window exists, preserving the desktop caller PID.
 * Setting LD_PRELOAD and GLIBC_TUNABLES after dropping capabilities lets the
 * single exec into unprivileged saildroid-host load the runtime environment
 * directly without a second self-exec round-trip. */
int main(int argc, char **argv) {
  if (!getuid() || geteuid() != getuid()) {
    fputs("Run SailDroid as the phone user\n", stderr);
    return 125;
  }
  if (!getenv("SAILDROID_LAUNCH_MONO_MS")) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
      char mono_buf[32];
      long long ms = (long long)now.tv_sec * 1000LL + now.tv_nsec / 1000000LL;
      snprintf(mono_buf, sizeof(mono_buf), "%lld", ms);
      setenv("SAILDROID_LAUNCH_MONO_MS", mono_buf, 1);
    }
  }
  /* Some vendor kernels expose this self-only control with mode 0400.
   * Clear the desktop service's protection before spawning any app children. */
  FILE *oom_score = fopen("/proc/self/oom_score_adj", "r");
  if (!oom_score) {
    perror("SailDroid OOM adjustment open");
    return 125;
  }
  int adjustment;
  int read_cnt = fscanf(oom_score, "%d", &adjustment);
  int closed = fclose(oom_score);
  if (read_cnt != 1 || closed == EOF) {
    fputs("SailDroid OOM adjustment read failed\n", stderr);
    return 125;
  }
  /* Children of the unprivileged host inherit no_new_privs and zero already.
   * Their exec cannot acquire file capabilities, so retain that verified zero. */
  if (adjustment != 0) {
    oom_score = fopen("/proc/self/oom_score_adj", "w");
    if (!oom_score) {
      perror("SailDroid OOM adjustment open");
      return 125;
    }
    int written = fputs("0\n", oom_score);
    closed = fclose(oom_score);
    if (written == EOF || closed == EOF) {
      fputs("SailDroid OOM adjustment write failed\n", stderr);
      return 125;
    }
  }
  struct rlimit current;
  if (getrlimit(RLIMIT_NICE, &current))
    return 125;
  /* Android Process.THREAD_PRIORITY_AUDIO (-16) and THREAD_PRIORITY_URGENT_AUDIO (-19),
   * as well as app startup perf hooks (e.g. Zhihu), require RLIMIT_NICE=40 while all
   * Linux capabilities are dropped and PR_SET_NO_NEW_PRIVS is locked before exec. */
  if (current.rlim_cur < 40) {
    struct rlimit limit = {40, 40};
    if (setrlimit(RLIMIT_NICE, &limit)) {
      perror("SailDroid scheduling setup");
      return 125;
    }
  }
  char path[PATH_MAX];
  ssize_t count = readlink("/proc/self/exe", path, sizeof(path) - 1);
  if (count <= 0 || count >= (ssize_t)sizeof(path) - 1)
    return 125;
  path[count] = 0;
  char *last = strrchr(path, '/');
  if (!last)
    return 125;
  if (sizeof(path) - (size_t)(last + 1 - path) < sizeof("saildroid-host"))
    return 125;
  char root[PATH_MAX];
  memcpy(root, path, (size_t)(last - path));
  root[last - path] = 0;
  char *root_sep = strrchr(root, '/');
  if (root_sep) {
    *root_sep = 0;
    if (wants_android_mount_ns(argc, argv) && needs_non_halium_android_ns())
      setup_non_halium_android_namespace(root);
  }
  struct __user_cap_header_struct header = {_LINUX_CAPABILITY_VERSION_3, 0};
  struct __user_cap_data_struct caps[2] = {{0}};
  if (syscall(SYS_capset, &header, caps) ||
      prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0))
    return 125;
  fputs("SDHOST=oom_policy|adjustment=0|scope=application-process\n", stderr);
  if (root_sep && wants_art_preload(argc, argv)) {
    prepare_art_preload(root);
  }
  strcpy(last + 1, "saildroid-host");
  struct stat status;
  if (lstat(path, &status) || !S_ISREG(status.st_mode) || status.st_uid ||
      (status.st_mode & 022)) {
    fputs("Untrusted SailDroid native host\n", stderr);
    return 125;
  }
  argv[0] = path;
  execv(path, argv);
  perror("SailDroid native host exec");
  return 125;
}
