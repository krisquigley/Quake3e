// Shaders for the asset pipeline test map kqcook1 (#140). Our own; no images,
// so nothing comes from the retail paks. MIT licence (tests/assets/LICENSE).

textures/kqcook/wall
{
	{
		map $lightmap
		rgbGen identity
	}
	{
		map $whiteimage
		blendFunc GL_DST_COLOR GL_ZERO
		rgbGen const ( 0.55 0.5 0.45 )
	}
}

textures/kqcook/floor
{
	{
		map $lightmap
		rgbGen identity
	}
	{
		map $whiteimage
		blendFunc GL_DST_COLOR GL_ZERO
		rgbGen const ( 0.35 0.4 0.45 )
	}
}

textures/kqcook/step
{
	{
		map $lightmap
		rgbGen identity
	}
	{
		map $whiteimage
		blendFunc GL_DST_COLOR GL_ZERO
		rgbGen const ( 0.6 0.45 0.3 )
	}
}

textures/kqcook/trim
{
	{
		map $lightmap
		rgbGen identity
	}
	{
		map $whiteimage
		blendFunc GL_DST_COLOR GL_ZERO
		rgbGen const ( 0.4 0.5 0.35 )
	}
}

textures/kqcook/pad
{
	surfaceparm nodamage
	{
		map $lightmap
		rgbGen identity
	}
	{
		map $whiteimage
		blendFunc GL_DST_COLOR GL_ZERO
		rgbGen const ( 0.8 0.7 0.2 )
	}
}

// faces nobody sees
textures/kqcook/caulk
{
	surfaceparm nodraw
	surfaceparm nolightmap
	surfaceparm nomarks
}

// trigger brushes: the game sets their contents
textures/kqcook/trigger
{
	surfaceparm nodraw
	surfaceparm nolightmap
	surfaceparm nonsolid
	surfaceparm trans
	surfaceparm noimpact
}

// the model cooker's test models (#144): flat colours, so a screenshot shows
// which model drew where; one-sided (the default), so a wrong winding shows
// as a missing model

kqmodel/red
{
	{
		map $whiteimage
		rgbGen const ( 1 0 0 )
	}
}

kqmodel/green
{
	{
		map $whiteimage
		rgbGen const ( 0 1 0 )
	}
}
