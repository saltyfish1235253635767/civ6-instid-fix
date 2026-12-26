-- InstIdFix: Standalone GameCore loader registration (LoadOrder=1, yields to C6SE Loader if present)
UPDATE GameCores
SET PackageId = 'a05d7882-a487-433d-8da3-dfbb65f2e29c',
    DllPrefix = 'GameCore_XP2_InstIdFix'
WHERE GameCore = 'Expansion2';
