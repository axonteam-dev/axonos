#!/usr/bin/env python3
"""Test the actual namespace copy and destruction mount-reference paths."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "core/ns.c").read_text()


def extract(signature):
    start = source.index(signature)
    return source[start:source.index("\n}\n", start) + 3]


copy = extract("static int mnt_copy_entries(")
put = extract("static void mnt_put(")
program = r"""
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <pthread.h>
#include <mount_ref.h>
#define NS_MNT_MAX 64
struct ns_mount { struct fs_mount_ref *object; };
struct ns_common { int refs; };
struct mnt_namespace {
    struct ns_common ns;
    struct ns_mount mounts[NS_MNT_MAX];
    int mount_count;
};
static struct mnt_namespace g_init_mnt;
static void kfree(void *p) { free(p); }
static int releases;
static void release_ref(struct fs_mount_ref *ref) { (void)ref; releases++; }
""" + copy + put + r"""
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct mnt_namespace shared;
static struct fs_mount_ref raced;
static void *copy_worker(void *arg) {
    (void)arg;
    for (int i = 0; i < 50000; i++) {
        struct mnt_namespace *child = calloc(1, sizeof(*child));
        assert(child);
        child->ns.refs = 1;
        pthread_mutex_lock(&lock);
        assert(mnt_copy_entries(child, &shared) == 0);
        pthread_mutex_unlock(&lock);
        pthread_mutex_lock(&lock);
        mnt_put(child);
        pthread_mutex_unlock(&lock);
    }
    return NULL;
}
int main(void) {
    struct fs_mount_ref object;
    fs_mount_ref_init(&object, release_ref);
    struct mnt_namespace *parent = calloc(1, sizeof(*parent));
    struct mnt_namespace *child = calloc(1, sizeof(*child));
    assert(parent && child);
    parent->ns.refs = child->ns.refs = 1;
    parent->mount_count = 1;
    parent->mounts[0].object = &object;
    assert(fs_mount_ref_attach(&object) == 0);
    fs_mount_ref_put(&object); /* parent owns the remaining reference */
    assert(mnt_copy_entries(child, parent) == 0);
    assert(object.refs == 2);
    mnt_put(parent);
    assert(object.refs == 1 && releases == 0);
    mnt_put(child);
    assert(releases == 1);

    struct fs_mount_ref good, saturated;
    fs_mount_ref_init(&good, release_ref);
    fs_mount_ref_init(&saturated, release_ref);
    saturated.refs = UINT32_MAX;
    struct mnt_namespace src = { .mount_count = 2 };
    struct mnt_namespace dst = {0};
    assert(fs_mount_ref_attach(&good) == 0);
    fs_mount_ref_put(&good);
    src.mounts[0].object = &good;
    src.mounts[1].object = &saturated;
    assert(mnt_copy_entries(&dst, &src) == -1);
    assert(dst.mount_count == 0 && good.refs == 1 && good.mounts == 1);
    fs_mount_ref_detach(&good);
    fs_mount_ref_put(&good);
    assert(releases == 2);
    fs_mount_ref_init(&raced, release_ref);
    pthread_t worker;
    assert(!pthread_create(&worker, NULL, copy_worker, NULL));
    for (int i = 0; i < 50000; i++) {
        pthread_mutex_lock(&lock);
        assert(fs_mount_ref_attach(&raced) == 0);
        shared.mounts[0].object = &raced;
        shared.mount_count = 1;
        pthread_mutex_unlock(&lock);
        pthread_mutex_lock(&lock);
        shared.mount_count = 0;
        shared.mounts[0].object = NULL;
        fs_mount_ref_detach(&raced);
        pthread_mutex_unlock(&lock);
        fs_mount_ref_put(&raced);
    }
    assert(!pthread_join(worker, NULL));
    fs_mount_ref_put(&raced);
    assert(releases == 3);
    puts("PASS: namespace mount copy, last release and overflow rollback");
}
"""
with tempfile.TemporaryDirectory(prefix="axon-mount-ns-refs-", dir="/tmp/opencode") as tmp:
    src = Path(tmp) / "test.c"
    exe = Path(tmp) / "test"
    src.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-pthread", "-I", str(root / "inc"),
                    str(src), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
