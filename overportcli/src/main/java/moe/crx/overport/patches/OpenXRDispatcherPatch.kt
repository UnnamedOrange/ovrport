package moe.crx.overport.patches

import moe.crx.overport.patching.Patch
import java.io.File

private object OpenXRDispatcherResources

val PATCH_OPENXR_DISPATCHER = Patch("patch_openxr_dispatcher") {
    selectWorkspace {
        file.resolve("root/lib").listFiles()?.forEach { archDirectory ->
            if (!archDirectory.isDirectory) return@forEach
            val resourcePath = "/openxr-dispatcher/lib/${archDirectory.name}/libopenxr_loader.so"
            val stream = OpenXRDispatcherResources::class.java.getResourceAsStream(resourcePath) ?: return@forEach
            stream.use { input ->
                File(archDirectory, "libopenxr_loader.so").outputStream().use { output ->
                    input.copyTo(output)
                }
            }
        }
    }
}
