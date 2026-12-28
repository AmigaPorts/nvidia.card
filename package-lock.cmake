# CPM Package Lock
# This file should be committed to version control

# CPMLicenses.cmake
CPMDeclarePackage(CPMLicenses.cmake
  VERSION 0.0.4
  GITHUB_REPOSITORY TheLartians/CPMLicenses.cmake
)
# Common CMake additions for Amiga
CPMDeclarePackage(CMakeAmigaCommon
  VERSION 1.0.9
  GIT_TAG 643f6aed4d688a57c5aade09a4da745f76034b3a
  GITHUB_REPOSITORY AmigaPorts/cmake-amiga-common-library
)
# Emu68 devicetree.resource
CPMDeclarePackage(devicetree.resource
  GIT_TAG 84fe330ef7a975407008ab3652f08fd4e96e0786
  GITHUB_REPOSITORY AmigaPorts/devicetree.resource
  EXCLUDE_FROM_ALL YES
)
# PCIe SDK for 68k and AmigaOS 4
CPMDeclarePackage(pcie.library
  GIT_TAG 364c0c8fa15f6ee8e9e7ec465078be25763d5542
  GITHUB_REPOSITORY AmigaPorts/pcie.library
  EXCLUDE_FROM_ALL YES
)

# Shared Picasso96 provider ABI
CPMDeclarePackage(rtg3d.library
  GIT_TAG 9a55af354e59603d5b5f1e0935b22c3f619b7976
  GITHUB_REPOSITORY AmigaPorts/rtg3d.library
  EXCLUDE_FROM_ALL YES
)
