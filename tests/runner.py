"""Runs the tests of a file one after another and says how each went.

A computer that is shared can stand still for a second or two, and some tests
look at what happens within seconds. With BLEP_TEST_AGAIN=1, as GitHub runs
them, a test that failed runs once more: what is wrong in blep fails twice. The
first failure is printed all the same, as "AGAIN".
"""
import os
import time


def tests_in(names, words=()):
    """The functions test_* of a module's globals(); with words, only those
    with one of them in the name."""
    return [f for name, f in names.items() if name.startswith("test_") and callable(f)
            and (not words or any(w in name for w in words))]


def run(tests, once):
    """once(test) prepares, runs the test and cleans up, and raises what went
    wrong. Returns the program's exit status."""
    tries = 2 if os.environ.get("BLEP_TEST_AGAIN") == "1" else 1
    failed = 0
    for test in tests:
        for left in reversed(range(tries)):
            start = time.time()
            try:
                once(test)
            except (Exception, SystemExit) as e:   # report every test, then fail at the end
                failed += not left
                print(f"{'AGAIN' if left else 'FAIL'} {test.__name__}: {type(e).__name__}: {e}", flush=True)
            else:
                print(f"ok   {test.__name__} ({time.time() - start:.1f}s)", flush=True)
                break
    print(f"{len(tests) - failed}/{len(tests)} passed", flush=True)
    return 1 if failed or not tests else 0
