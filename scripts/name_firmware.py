Import("env")

from pathlib import Path
import shutil


variant = env.subst("$PIOENV").replace("esp32-s3-", "", 1).replace("-", "_")


def copy_named_firmware(source, target, env):
    firmware_path = Path(target[0].get_abspath())
    named_path = firmware_path.with_name("firmware_" + variant + ".bin")
    shutil.copy2(firmware_path, named_path)
    print("Created " + str(named_path))


env.AddPostAction("$BUILD_DIR/${PROGNAME}.bin", copy_named_firmware)
