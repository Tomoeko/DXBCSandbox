// SPDX-License-Identifier: GPL-3.0-only
using System;
using System.IO;
using UnityEditor;
using UnityEngine;
using UnityEngine.Rendering;

public static class BuildControlledFixture {
    public static void Build() {
        var args = Environment.GetCommandLineArgs();
        var option = Array.IndexOf(args, "-vrcaFixtureOutput");
        if (option < 0 || option + 1 >= args.Length || Directory.Exists(args[option + 1])) {
            throw new InvalidOperationException("A new -vrcaFixtureOutput directory is required.");
        }
        var output = args[option + 1];
        PlayerSettings.SetUseDefaultGraphicsAPIs(BuildTarget.StandaloneWindows64, false);
        PlayerSettings.SetGraphicsAPIs(BuildTarget.StandaloneWindows64,
            new[] { GraphicsDeviceType.Direct3D11 });
        AssetDatabase.SaveAssets();
        Directory.CreateDirectory(output);
        var result = BuildPipeline.BuildAssetBundles(output, new[] {
            new AssetBundleBuild {
                assetBundleName = "controlled",
                assetNames = new[] { "Assets/Controlled.shader" }
            }
        }, BuildAssetBundleOptions.UncompressedAssetBundle | BuildAssetBundleOptions.StrictMode |
           BuildAssetBundleOptions.ForceRebuildAssetBundle, BuildTarget.StandaloneWindows64);
        if (!result || !File.Exists(Path.Combine(output, "controlled"))) {
            throw new InvalidDataException("Controlled Windows shader fixture was not built.");
        }
        File.WriteAllText(Path.Combine(output, "editor.txt"), Application.unityVersion + "\n");
    }
}
