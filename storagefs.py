import csv
import os
import subprocess

from SCons.Script import AlwaysBuild

Import("env")


STORAGE_LABEL = "storage"
STORAGE_DATA_DIR = "storage_data"
STORAGE_IMAGE_NAME = "storage.bin"


def parse_size(value):
    value = value.strip()
    if value.lower().startswith("0x"):
        return int(value, 16)

    multipliers = {
        "k": 1024,
        "kb": 1024,
        "m": 1024 * 1024,
        "mb": 1024 * 1024,
    }
    suffix = "".join(ch for ch in value.lower() if ch.isalpha())
    number = value[: len(value) - len(suffix)] if suffix else value
    return int(number) * multipliers.get(suffix, 1)


def find_partition(label):
    table_path = env.subst("$PARTITIONS_TABLE_CSV")
    with open(table_path, newline="", encoding="utf-8") as csvfile:
        for row in csv.reader(csvfile):
            if not row or row[0].strip().startswith("#"):
                continue
            if len(row) < 5 or row[0].strip() != label:
                continue
            return {
                "name": row[0].strip(),
                "type": row[1].strip(),
                "subtype": row[2].strip(),
                "offset": parse_size(row[3]),
                "size": parse_size(row[4]),
            }
    raise RuntimeError(f"Partition '{label}' not found in {table_path}")


storage_partition = find_partition(STORAGE_LABEL)
storage_data_dir = os.path.join(env.subst("$PROJECT_DIR"), STORAGE_DATA_DIR)
storage_image = os.path.join(env.subst("$BUILD_DIR"), STORAGE_IMAGE_NAME)
mkspiffs = os.path.join(
    env.PioPlatform().get_package_dir("tool-mkspiffs") or "",
    "mkspiffs_espressif32_arduino",
)
esptool = os.path.join(
    env.PioPlatform().get_package_dir("tool-esptoolpy") or "",
    "esptool.py",
)


def has_storage_files():
    if not os.path.isdir(storage_data_dir):
        return False
    return any(
        files
        for _root, _dirs, files in os.walk(storage_data_dir)
        if any(not name.startswith(".") for name in files)
    )


def build_storage_image(target, source, env):
    if not has_storage_files():
        print(
            "storage_data is empty. Put initial files under '%s' before building storage."
            % os.path.relpath(storage_data_dir, env.subst("$PROJECT_DIR"))
        )
        return 1

    os.makedirs(os.path.dirname(str(target[0])), exist_ok=True)
    cmd = [
        mkspiffs,
        "-c",
        storage_data_dir,
        "-s",
        str(storage_partition["size"]),
        "-p",
        "256",
        "-b",
        "4096",
        str(target[0]),
    ]
    print(
        "Building storage image from '%s' to %s"
        % (os.path.relpath(storage_data_dir, env.subst("$PROJECT_DIR")), target[0])
    )
    return subprocess.call(cmd)


def upload_storage_image(target, source, env):
    if env.subst("$UPLOAD_PROTOCOL") == "espota":
        print("uploadstorage requires a serial upload environment such as esp32dev")
        return 1

    env.AutodetectUploadPort()
    board = env.BoardConfig()
    cmd = [
        env.subst("$PYTHONEXE"),
        esptool,
        "--chip",
        board.get("build.mcu", "esp32"),
        "--port",
        env.subst("$UPLOAD_PORT"),
        "--baud",
        env.subst("$UPLOAD_SPEED"),
        "--before",
        board.get("upload.before_reset", "default_reset"),
        "--after",
        board.get("upload.after_reset", "hard_reset"),
        "write_flash",
        "-z",
        hex(storage_partition["offset"]),
        str(source[0]),
    ]
    print("Uploading storage image to %s" % hex(storage_partition["offset"]))
    return subprocess.call(cmd)


storage_image_target = env.Command(storage_image, [], build_storage_image)
AlwaysBuild(storage_image_target)

env.AddCustomTarget(
    "buildstorage",
    storage_image_target,
    [],
    title="Build Storage Image",
    description="Build SPIFFS image for the storage partition",
)

env.AddCustomTarget(
    "uploadstorage",
    storage_image_target,
    upload_storage_image,
    title="Upload Storage Image",
    description="Upload SPIFFS image to the storage partition over serial",
)
