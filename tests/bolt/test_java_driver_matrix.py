"""Run the Bolt integration suite with several official Neo4j Java drivers.

The Java driver is not installed through a package manager in CI; both matrix
jars are pre-provisioned in NEO4J_JAVA_DRIVER_LIB_DIR by the workflow (the 5.28
driver comes from the Neo4j distribution / Maven, the 4.4 driver from Maven
Central).  If the 4.4 jar is absent (local dev), it is downloaded into the build
cache with retries.  The matrix is intentionally explicit so the tested
protocol/driver generations are visible in one place, matching the Python and
JS matrices.
"""

import os
import re
import subprocess
import sys
import time
import urllib.request
from pathlib import Path

import pytest


# Keep this list aligned with test_python_driver_matrix.py / test_js_driver_matrix.py:
# one Bolt 4.4 driver and one current 5.x driver.  The 5.x jar comes from the
# Neo4j distribution, whose patch version moves between CI images; discover the
# installed 5.28.x version instead of pinning a patch release.
_DRIVER_GLOB_PREFIX = "5.28"


def _discover_5x_version():
    lib_dir = os.environ.get("NEO4J_JAVA_DRIVER_LIB_DIR")
    if not lib_dir:
        return _DRIVER_GLOB_PREFIX + ".x"
    jars = sorted(Path(lib_dir).glob(f"neo4j-java-driver-{_DRIVER_GLOB_PREFIX}.*.jar"))
    if jars:
        match = re.search(r"neo4j-java-driver-([0-9.]+)\.jar$", jars[-1].name)
        if match:
            return match.group(1)
    return _DRIVER_GLOB_PREFIX + ".x"


JAVA_DRIVER_VERSIONS = [
    "4.4.3",
    _discover_5x_version(),
]


def _project_root():
    return Path(__file__).resolve().parents[2]


def _cache_root():
    return Path(
        os.environ.get(
            "EUGRAPH_JAVA_DRIVER_CACHE",
            _project_root() / "build" / "java_driver_jars",
        )
    )


def _driver_jar_for_version(version):
    """Return the driver jar, downloading the pinned 4.4 artifact if needed."""
    override = os.environ.get(f"EUGRAPH_JAVA_DRIVER_{version.replace('.', '_')}_JAR")
    if override:
        jar = Path(override)
        assert jar.is_file(), f"driver jar not found: {jar}"
        return jar

    # CI pre-provisions both matrix jars in the driver lib directory; prefer
    # that over a runtime Maven Central download (shared runner IPs get 429).
    lib_dir = os.environ.get("NEO4J_JAVA_DRIVER_LIB_DIR")
    if lib_dir:
        candidate = Path(lib_dir) / f"neo4j-java-driver-{version}.jar"
        if candidate.is_file():
            return candidate

    if version.startswith("4.4."):
        jar = _cache_root() / f"neo4j-java-driver-{version}.jar"
        if not jar.is_file():
            jar.parent.mkdir(parents=True, exist_ok=True)
            url = (
                "https://repo1.maven.org/maven2/org/neo4j/driver/"
                f"neo4j-java-driver/{version}/neo4j-java-driver-{version}.jar"
            )
            last_error = None
            for attempt in range(3):
                try:
                    urllib.request.urlretrieve(url, jar)
                    last_error = None
                    break
                except Exception as exc:  # noqa: BLE001 - retry transient 429s
                    last_error = exc
                    time.sleep(5 * (attempt + 1))
            if last_error is not None:
                pytest.fail(f"cannot download Neo4j Java driver {version}: {last_error}")
        return jar

    lib_dir = os.environ.get("NEO4J_JAVA_DRIVER_LIB_DIR")
    assert lib_dir, "NEO4J_JAVA_DRIVER_LIB_DIR is not set"
    if version.endswith(".x"):
        jars = sorted(Path(lib_dir).glob(f"neo4j-java-driver-{_DRIVER_GLOB_PREFIX}.*.jar"))
        assert jars, (
            f"no neo4j-java-driver-{_DRIVER_GLOB_PREFIX}.*.jar under {lib_dir}; "
            "set NEO4J_JAVA_DRIVER_LIB_DIR or CMake's NEO4J_JAVA_DRIVER_JAR"
        )
        return jars[-1]
    jar = Path(lib_dir) / f"neo4j-java-driver-{version}.jar"
    assert jar.is_file(), f"driver jar not found: {jar}"
    return jar


def _classpath(version):
    lib_dir = os.environ.get("NEO4J_JAVA_DRIVER_LIB_DIR")
    assert lib_dir, "NEO4J_JAVA_DRIVER_LIB_DIR is not set"
    # The 5.28 driver from the Neo4j distribution is unshaded; its dependencies
    # are in the same lib directory.  The 4.4 driver is shaded, but putting it
    # first still lets the JVM resolve any shared helpers from the lib dir.
    return f"{_driver_jar_for_version(version)}{os.pathsep}{Path(lib_dir) / '*'}"


@pytest.mark.parametrize("driver_version", JAVA_DRIVER_VERSIONS)
def test_official_java_driver_compatibility(driver_version):
    project_root = _project_root()
    java_source = project_root / "tests" / "bolt" / "TestJavaDriver.java"
    workdir = Path(
        os.environ.get("JAVA_DRIVER_WORKDIR", "/tmp/java-driver-bolt-test")
    )
    classes = workdir / f"classes-{driver_version}"
    classes.mkdir(parents=True, exist_ok=True)
    cp = _classpath(driver_version)

    env = os.environ.copy()
    env["EUGRAPH_BOLT_PORT"] = os.environ.get("EUGRAPH_BOLT_PORT", "17687")

    javac = subprocess.run(
        ["javac", "-cp", cp, "-d", str(classes), str(java_source)],
        capture_output=True,
        text=True,
    )
    assert javac.returncode == 0, javac.stderr or javac.stdout

    java = subprocess.run(
        ["java", "-cp", f"{cp}{os.pathsep}{classes}", "TestJavaDriver"],
        capture_output=True,
        text=True,
        env=env,
        timeout=180,
    )
    assert java.returncode == 0, java.stderr or java.stdout
    assert "Java driver integration test passed" in java.stdout
