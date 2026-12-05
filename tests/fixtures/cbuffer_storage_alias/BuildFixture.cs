// SPDX-License-Identifier: GPL-3.0-only
using System;
using System.IO;
using UnityEditor;
using UnityEngine;
using UnityEngine.Rendering;

public static class BuildStorageAliasFixture {
    public static void Run() {
        var arguments = Environment.GetCommandLineArgs();
        string source = arguments[Array.IndexOf(arguments, "-probeShader") + 1];
        string output = arguments[Array.IndexOf(arguments, "-probeOutput") + 1];
        if (Directory.Exists(output) || !source.StartsWith("Assets/", StringComparison.Ordinal) ||
            !File.Exists(source))
            throw new IOException("An imported controlled shader and new output are required.");
        AssetDatabase.ImportAsset(source, ImportAssetOptions.ForceSynchronousImport);
        var shader = AssetDatabase.LoadAssetAtPath<Shader>(source);
        if (!shader || shader.name != "Controlled/StorageAliases")
            throw new InvalidDataException("Controlled shader identity differs.");
        PlayerSettings.SetUseDefaultGraphicsAPIs(BuildTarget.StandaloneWindows64, false);
        PlayerSettings.SetGraphicsAPIs(BuildTarget.StandaloneWindows64,
            new[] {GraphicsDeviceType.Direct3D11});
        Directory.CreateDirectory(output);
        var result = BuildPipeline.BuildAssetBundles(output, new[] {new AssetBundleBuild {
            assetBundleName = "controlled-storage-alias", assetNames = new[] {source}
        }}, BuildAssetBundleOptions.UncompressedAssetBundle | BuildAssetBundleOptions.StrictMode |
            BuildAssetBundleOptions.ForceRebuildAssetBundle, BuildTarget.StandaloneWindows64);
        if (!result) throw new InvalidOperationException("Controlled shader build failed.");
    }
}
